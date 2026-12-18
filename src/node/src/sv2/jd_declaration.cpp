// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/jd_declaration.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include <kth/domain/chain/output.hpp>
#include <kth/domain/chain/transaction.hpp>
#include <kth/node/sv2/primitives.hpp>
#include <kth/node/user_agent.hpp>

namespace kth::node::sv2 {

namespace {

// A stale notice on every reply must not allocate without end. After this
// many new tokens in a row the declaration waits, as on any reply that says
// to try later, and is declared again from the next start().
constexpr uint32_t max_payout_restarts = 8;

// Whether the chunks already held plus the tail of the ending message fit
// one coinbase.
[[nodiscard]] bool fits_coinbase(data_chunk const& chunks, data_chunk const& tail) {
    return tail.size() <= max_coinbase_tx_size && chunks.size() <= max_coinbase_tx_size - tail.size();
}

template <typename Message>
data_chunk frame(Message const& message) {
    auto const payload = to_data_chunk(message);
    auto bytes = to_data_chunk(message_header{framed_extension_type<Message>(),
        Message::message_type, static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

// Bytes that do not fit a B0_64K field go out as chunks. The returned tail is
// what the core message still carries, and it is at most 65,535 bytes.
template <typename Message>
data_chunk chunk_prefix(Message sample, data_chunk const& field, data_chunk& tail) {
    auto split = chunk_field(field, u24_max - sample.serialized_size());
    data_chunk frames;
    for (auto& piece : split.chunks) {
        sample.chunk = std::move(piece);
        auto const bytes = frame(sample);
        frames.insert(frames.end(), bytes.begin(), bytes.end());
    }
    tail = std::move(split.tail);
    return frames;
}

template <typename Message>
std::optional<Message> parse(byte_span payload) {
    byte_reader source(payload);
    auto message = Message::from_data(source);
    if ( ! message || ! source.is_exhausted()) return std::nullopt;
    return std::move(*message);
}

// Request id of a reply this client understands, when the frame parses.
// Empty when the frame is not one of those replies or does not parse: the
// caller then applies the ordinary state checks.
std::optional<uint32_t> reply_request_id(jd_peer peer, message_header const& header,
    byte_span payload) {
    if (header.extension() == requested_payout_outputs_extension) {
        if (header.channel_msg()) return std::nullopt;
        if (peer == jd_peer::verify) {
            switch (header.msg_type) {
                case verify_payout_outputs_success::message_type:
                    if (auto message = parse<verify_payout_outputs_success>(payload)) {
                        return message->request_id;
                    }
                    return std::nullopt;
                case verify_payout_outputs_error::message_type:
                    if (auto message = parse<verify_payout_outputs_error>(payload)) {
                        return message->request_id;
                    }
                    return std::nullopt;
                case payout_outputs_chunk::message_type:
                    if (auto message = parse<payout_outputs_chunk>(payload)) {
                        return message->request_id;
                    }
                    return std::nullopt;
                default:
                    return std::nullopt;
            }
        }
        if (peer != jd_peer::declaration) return std::nullopt;
        switch (header.msg_type) {
            case request_payout_outputs_success::message_type:
                if (auto message = parse<request_payout_outputs_success>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            case request_payout_outputs_error::message_type:
                if (auto message = parse<request_payout_outputs_error>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            case payout_outputs_chunk::message_type:
                if (auto message = parse<payout_outputs_chunk>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            default:
                return std::nullopt;
        }
    }
    if (header.extension() == large_templates_extension) {
        if (peer != jd_peer::declaration || header.channel_msg()) return std::nullopt;
        if (header.msg_type == provide_missing_transactions_positions::message_type) {
            if (auto message = parse<provide_missing_transactions_positions>(payload)) {
                return message->request_id;
            }
        }
        if (header.msg_type == allocate_mining_job_token_coinbase_outputs::message_type) {
            if (auto message = parse<allocate_mining_job_token_coinbase_outputs>(payload)) {
                return message->request_id;
            }
        }
        return std::nullopt;
    }
    if (header.extension() != 0) return std::nullopt;
    if (peer == jd_peer::declaration && ! header.channel_msg()) {
        switch (header.msg_type) {
            case allocate_mining_job_token_success::message_type:
                if (auto message = parse<allocate_mining_job_token_success>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            case declare_mining_job_success::message_type:
                if (auto message = parse<declare_mining_job_success>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            case declare_mining_job_error::message_type:
                if (auto message = parse<declare_mining_job_error>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            case provide_missing_transactions::message_type:
                if (auto message = parse<provide_missing_transactions>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            default:
                break;
        }
    }
    if (peer == jd_peer::mining && header.channel_msg()) {
        switch (header.msg_type) {
            case set_custom_mining_job_success::message_type:
                if (auto message = parse<set_custom_mining_job_success>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            case set_custom_mining_job_error::message_type:
                if (auto message = parse<set_custom_mining_job_error>(payload)) {
                    return message->request_id;
                }
                return std::nullopt;
            default:
                break;
        }
    }
    return std::nullopt;
}

std::optional<domain::chain::output::list> pool_outputs(byte_span bytes, uint64_t revenue) {
    byte_reader source(bytes);
    auto const count = source.read_variable_little_endian();
    // A serialized output needs at least a value and a script length. Bound
    // the count before any allocation, even for a short malicious response.
    if ( ! count || *count == 0 || *count > source.remaining_size() / 9) {
        return std::nullopt;
    }
    domain::chain::output::list outputs;
    outputs.reserve(static_cast<size_t>(*count));
    for (size_t i = 0; i < *count; ++i) {
        auto output = domain::chain::output::from_data(source, true);
        if ( ! output || output->value() != 0 || output->token_data()) return std::nullopt;
        outputs.push_back(std::move(*output));
    }
    if ( ! source.is_exhausted()) return std::nullopt;
    outputs.front().set_value(revenue);
    return outputs;
}

// The returned outputs already sum to the template revenue. Do not move that
// revenue into the first output or keep the allocation placeholders.
std::optional<domain::chain::output::list> payout_outputs(byte_span bytes, uint64_t revenue) {
    byte_reader source(bytes);
    auto const count = source.read_variable_little_endian();
    if ( ! count || *count == 0 || *count > source.remaining_size() / 9) {
        return std::nullopt;
    }
    domain::chain::output::list outputs;
    outputs.reserve(static_cast<size_t>(*count));
    uint64_t sum = 0;
    for (size_t i = 0; i < *count; ++i) {
        auto output = domain::chain::output::from_data(source, true);
        if ( ! output || output->token_data()) return std::nullopt;
        if (sum > std::numeric_limits<uint64_t>::max() - output->value()) return std::nullopt;
        sum += output->value();
        outputs.push_back(std::move(*output));
    }
    if ( ! source.is_exhausted() || sum != revenue) return std::nullopt;
    return outputs;
}

// RequestPayoutOutputs and VerifyPayoutOutputs name the same template, token
// and script head, so the verify node recomputes what the pool answered.
template <typename Request>
Request payout_request(uint32_t request_id, data_chunk const& token,
    blockchain::mining_template const& value, data_chunk const& script_head) {
    Request message;
    message.request_id = request_id;
    message.mining_job_token = token;
    message.available_payout_value = value.coinbase_value;
    message.height = uint32_t(value.height);
    message.prev_hash = value.previous_block_hash;
    message.nbits = value.bits;
    // The pool writes the coinbase tag after this head. This node has no
    // setting that names its operator, so operator_name stays empty; the node
    // line comes from the user agent its peers and getnetworkinfo see.
    message.coinbase_script_head = script_head;
    message.node_subversion = get_user_agent({});
    return message;
}

} // namespace

jd_declaration::jd_declaration(std::string identity, bool full_template)
    : identity_(std::move(identity))
    , full_template_(full_template)
{}

bool jd_declaration::pending() const {
    return state_ == state::allocating || state_ == state::requesting
        || state_ == state::verifying || state_ == state::declaring
        || state_ == state::installing;
}

void jd_declaration::use_payout_outputs(bool enabled) {
    if (pending()) return;
    payout_outputs_ = enabled;
}

void jd_declaration::use_verification(bool enabled) {
    if (pending()) return;
    verification_ = enabled;
}

void jd_declaration::use_large_templates(bool enabled) {
    if (pending()) return;
    large_templates_ = enabled;
}

void jd_declaration::use_mining_large_templates(bool enabled) {
    if (pending()) return;
    mining_large_templates_ = enabled;
}

void jd_declaration::use_verify_large_templates(bool enabled) {
    if (pending()) return;
    verify_large_templates_ = enabled;
}

void jd_declaration::use_full_template() {
    if (pending()) return;
    full_template_ = true;
}

void jd_declaration::clear_chunks() {
    allocation_chunks_.clear();
    payout_chunks_.clear();
    verify_chunks_.clear();
    allocation_chunk_count_ = 0;
    payout_chunk_count_ = 0;
    verify_chunk_count_ = 0;
}

jd_declaration::result jd_declaration::append_chunk(data_chunk& stored, size_t& count, data_chunk chunk) {
    if (count >= coinbase_chunk_cap) return fail("too many coinbase chunks");
    // The rebuilt outputs are part of a coinbase, so they are bounded by the
    // consensus coinbase size, checked before they grow (chunking rule 6).
    if (chunk.size() > max_coinbase_tx_size || stored.size() > max_coinbase_tx_size - chunk.size()) {
        return fail("coinbase chunks exceed the consensus coinbase size");
    }
    stored.insert(stored.end(), chunk.begin(), chunk.end());
    ++count;
    return {};
}

std::optional<mining::declared_work> const& jd_declaration::work() const {
    return work_;
}

bool jd_declaration::has_template() const {
    return has_template_;
}

blockchain::mining_template const& jd_declaration::template_value() const {
    return template_;
}

bool jd_declaration::can_push_solution() const {
    return full_template_ && (state_ == state::installing || state_ == state::accepted);
}

bool jd_declaration::full_template() const {
    return full_template_;
}

void jd_declaration::supersede() {
    if ( ! pending()) return;
    // start() will issue the next id on this same object. Remember this one
    // so a reply that arrives after that start is not applied to the new work.
    if (retired_request_ids_.size() == max_retired_request_ids) {
        retired_request_ids_.pop_front();
    }
    retired_request_ids_.push_back(request_id_);
    state_ = state::idle;
    work_.reset();
    payout_.reset();
    unverified_work_.reset();
    transactions_.clear();
    clear_chunks();
}

bool jd_declaration::retired(uint32_t id) const {
    return std::find(retired_request_ids_.begin(), retired_request_ids_.end(), id)
        != retired_request_ids_.end();
}

void jd_declaration::note_target(hash_digest const& target) {
    // A SetTarget applies to every job the pool receives after it (sv2-spec
    // 5.3.21). The pool fixes the custom job's target when it reads
    // SetCustomMiningJob, and a SetTarget it sent before that arrives ahead
    // of the Success. So the last one before the Success is the job's, and
    // the job keeps it after the Success.
    if (pending()) {
        channel_.target = target;
        if (work_) work_->upstream_target = target;
    }
}

jd_declaration::result jd_declaration::fail(std::string reason) {
    state_ = state::failed;
    work_.reset();
    payout_.reset();
    unverified_work_.reset();
    transactions_.clear();
    clear_chunks();
    // template_ stays. Fallback republishes that selection with the solo payout.
    result out;
    out.error = std::move(reason);
    return out;
}

jd_declaration::result jd_declaration::start(blockchain::mining_template value,
    open_extended_mining_channel_success const& channel) {
    if (pending() || state_ == state::failed) return fail("declaration is not idle");
    if (identity_.empty() || identity_.size() > b0_255_max
        || request_id_ == std::numeric_limits<uint32_t>::max()) {
        return fail("invalid declaration identity or exhausted request ids");
    }
    if (channel.channel_id == channel.group_channel_id
        || channel.extranonce_size < jd_session::min_extranonce_size
        || channel.extranonce_prefix.size() + size_t{channel.extranonce_size} > 32
        || std::all_of(channel.target.begin(), channel.target.end(), [](uint8_t x) { return x == 0; })) {
        return fail("invalid declaration channel");
    }
    if (full_template_ && ! large_templates_ && value.selection.txs.size() > b0_64k_max) {
        // Full-template puts every txid in DeclareMiningJob.wtxid_list, which
        // is SEQ0_64K[U256] (sv2-spec 6.4.4). Coinbase-only sends only the
        // merkle path, so a Bitcoin Cash block of any transaction count fits.
        // With BCH large templates (0x4C54) the list is paged instead.
        return fail("full-template transaction list exceeds the SEQ0_64K limit of 65535");
    }
    transactions_.clear();
    size_t retained = 0;
    for (auto const& tx : value.selection.txs) {
        if ( ! tx) return fail("null declaration transaction");
        if (full_template_) {
            domain::chain::transaction const& transaction = *tx;
            auto const raw_size = transaction.serialized_size(true);
            // The whole template stays local. A ProvideMissingTransactions
            // reply is checked later, and only for the transactions named in it.
            // Bitcoin Cash's block size limit is adaptive (ABLA), so the bound is
            // this template's own consensus size limit, not a fixed number.
            if (raw_size > value.size_limit || retained > value.size_limit - raw_size) {
                return fail("retained template transactions exceed the template's consensus block size limit");
            }
            retained += raw_size;
            // These are the same BCH network bytes the local Template Provider
            // returns. Keep them once so missing-transaction replies use them intact.
            transactions_.push_back(to_data_chunk(transaction, true));
        }
    }
    channel_ = channel;
    template_ = std::move(value);
    has_template_ = true;
    restarts_ = 0;
    restart_ = false;
    return send_allocation();
}

jd_declaration::result jd_declaration::send_allocation() {
    if (request_id_ == std::numeric_limits<uint32_t>::max()) {
        return fail("invalid declaration identity or exhausted request ids");
    }
    ++request_id_;
    restart_ = false;
    token_.clear();
    script_head_.clear();
    clear_chunks();
    reservation_ = 0;
    work_.reset();
    payout_.reset();
    unverified_work_.reset();
    state_ = state::allocating;
    result out;
    out.declaration = frame(allocate_mining_job_token{identity_, request_id_});
    out.progress = true;
    return out;
}

jd_declaration::result jd_declaration::retry_allocation() {
    // Staleness is a tip or anchor race, never a pool failure: the client
    // keeps its installed job and does not fail over on it (CHIP-2026-12,
    // 0x5052 PayoutOutputsStale).
    if (restarts_ >= max_payout_restarts) return defer();
    ++restarts_;
    return send_allocation();
}

bool jd_declaration::later(std::string_view code) const {
    // The pool's node is on another block than this one, or the pool could not
    // check the job at the moment. Both pass by themselves, and neither is a
    // judgement of the job.
    return code == error_stale_chain_tip || code == error_template_unavailable
        || (payout_outputs_ && code == error_stale_payout_outputs);
}

jd_declaration::result jd_declaration::defer() {
    // The same end as supersede(): the request is over, and a late reply to it
    // must not be applied to the declaration that follows.
    if (retired_request_ids_.size() == max_retired_request_ids) {
        retired_request_ids_.pop_front();
    }
    retired_request_ids_.push_back(request_id_);
    state_ = state::idle;
    restart_ = false;
    work_.reset();
    payout_.reset();
    unverified_work_.reset();
    transactions_.clear();
    clear_chunks();
    // template_ stays, as after fail(): the solo payout keeps that selection.
    result out;
    out.deferred = true;
    return out;
}

jd_declaration::result jd_declaration::declare_work(data_chunk token) {
    if ( ! full_template_) return install(std::move(token));
    declare_mining_job message;
    message.request_id = request_id_;
    message.mining_job_token = std::move(token);
    message.version = template_.version;
    message.coinbase_tx_prefix = work_->coinbase_tx_prefix;
    declare_mining_job_coinbase_suffix suffix_chunk;
    suffix_chunk.request_id = request_id_;
    data_chunk suffix_frames;
    if (work_->coinbase_tx_suffix.size() > b0_64k_max && ! large_templates_) {
        return fail("coinbase suffix exceeds 65535 bytes without 0x4C54");
    }
    suffix_frames = chunk_prefix(suffix_chunk, work_->coinbase_tx_suffix, message.coinbase_tx_suffix);
    // BCH has no SegWit: the spec's wtxid list carries ordinary transaction
    // ids in the Template Provider's CTOR order, with no witness commitment.
    auto const& txs = template_.selection.txs;
    // DeclareMiningJob's own list holds at most SEQ0_64K ids. With 0x4C54
    // the earlier ids go first, in full pages, and DeclareMiningJob carries
    // the last 1 to 65535. start() refused a longer list without 0x4C54.
    auto const tail = txs.empty() ? size_t{0} : (txs.size() - 1) % b0_64k_max + 1;
    auto const paged = txs.size() - tail;
    data_chunk frames = std::move(suffix_frames);
    for (size_t begin = 0; begin < paged; begin += b0_64k_max) {
        declare_mining_job_transactions page;
        page.request_id = request_id_;
        page.txid_list.reserve(b0_64k_max);
        for (size_t index = begin; index < begin + b0_64k_max; ++index) {
            page.txid_list.push_back(txs[index]->hash());
        }
        auto const bytes = frame(page);
        frames.insert(frames.end(), bytes.begin(), bytes.end());
    }
    for (size_t index = paged; index < txs.size(); ++index) message.wtxid_list.push_back(txs[index]->hash());
    if (message.serialized_size() > jd_frame_max_payload) {
        return fail("DeclareMiningJob exceeds the SV2 frame maximum");
    }
    auto const declaration = frame(message);
    frames.insert(frames.end(), declaration.begin(), declaration.end());
    state_ = state::declaring;
    result out;
    out.declaration = std::move(frames);
    out.progress = true;
    return out;
}

jd_declaration::result jd_declaration::request_payout(data_chunk token, size_t reservation) {
    auto head = mining::payout_coinbase_script_head(template_.height, request_id_);
    if ( ! head) return fail("template height does not fit the payout request");
    token_ = std::move(token);
    reservation_ = reservation;
    script_head_ = std::move(*head);
    token_epoch_ = notice_epoch_;
    auto const message = payout_request<request_payout_outputs>(request_id_, token_,
        template_, script_head_);
    if (message.serialized_size() > jd_message_max_payload) {
        return fail("payout request exceeds the local frame limit");
    }
    state_ = state::requesting;
    result out;
    out.declaration = frame(message);
    out.progress = true;
    return out;
}

jd_declaration::result jd_declaration::install(data_chunk token) {
    set_custom_mining_job message;
    message.channel_id = channel_.channel_id;
    message.request_id = request_id_;
    message.mining_job_token = std::move(token);
    message.version = template_.version;
    message.prev_hash = template_.previous_block_hash;
    message.ntime_start = template_.current_time;
    message.nbits = template_.bits;
    message.coinbase_tx_version = work_->coinbase_version;
    message.coinbase_prefix = work_->coinbase_prefix;
    message.coinbase_tx_input_sequence = work_->coinbase_input_sequence;
    set_custom_mining_job_coinbase_outputs output_chunk;
    output_chunk.channel_id = channel_.channel_id;
    output_chunk.request_id = request_id_;
    data_chunk output_frames;
    if (work_->coinbase_tx_outputs.size() > b0_64k_max && ! mining_large_templates_) {
        return fail("coinbase outputs exceed 65535 bytes without 0x4C54 on the mining connection");
    }
    output_frames = chunk_prefix(output_chunk, work_->coinbase_tx_outputs, message.coinbase_tx_outputs);
    message.coinbase_tx_locktime = work_->coinbase_locktime;
    message.merkle_path = work_->merkle_path;
    state_ = state::installing;
    auto const job = frame(message);
    output_frames.insert(output_frames.end(), job.begin(), job.end());
    result out;
    out.mining = std::move(output_frames);
    out.progress = true;
    return out;
}

jd_declaration::result jd_declaration::note_stale(byte_span payload) {
    if ( ! parse<payout_outputs_stale>(payload)) return fail("malformed payout stale notice");
    if (state_ == state::failed) return {};
    ++notice_epoch_;
    // One request stays in flight. The reply that is already owed is consumed,
    // then a new token is allocated. A second request is not sent early.
    if (pending()) {
        restart_ = true;
        return {};
    }
    // Nothing is in flight. An installed job keeps the outputs of the token
    // it was declared with, and the pool counts shares on it only for as
    // long as it keeps that job. A declaration that ended on a stale answer
    // waits for exactly this. Either way the template is declared again.
    if ( ! has_template_) return {};
    result out;
    out.outdated = true;
    return out;
}

jd_declaration::result jd_declaration::accept_payout(request_payout_outputs_success const& success) {
    if ((success.flags & ~exact_outputs_flag) != 0) return fail("payout outputs set unknown flags");
    bool const exact = (success.flags & exact_outputs_flag) != 0;
    uint32_t version = 1;
    uint32_t sequence = 0xffffffffu;
    uint32_t locktime = 0;
    if (exact) {
        version = success.coinbase_tx_version;
        sequence = success.coinbase_tx_input_sequence;
        locktime = success.coinbase_tx_locktime;
        // Any other version makes the block's coinbase invalid under BCH consensus.
        if (version < kth::transaction_version_min || version > kth::transaction_version_max) {
            return fail("coinbase_tx_version is outside 1..2");
        }
        // is_final's time is the previous block's median time past. min_time
        // is that median plus one. One input is required: an empty input list
        // would be vacuously final and would hide a non-final sequence.
        domain::chain::transaction const coinbase{
            version, locktime,
            domain::chain::input::list{domain::chain::input{
                domain::chain::output_point{}, domain::chain::script{}, sequence}},
            domain::chain::output::list{}};
        if ( ! coinbase.is_final(template_.height, template_.min_time - 1)) {
            return fail("coinbase_tx_locktime and coinbase_tx_input_sequence are not final");
        }
    } else if (success.coinbase_tx_version != 0 || success.coinbase_tx_input_sequence != 0
        || success.coinbase_tx_locktime != 0) {
        return fail("payout coinbase fields are not zero");
    }
    if (success.coinbase_tx_outputs.size() > reservation_) {
        return fail("payout outputs exceed the token reservation");
    }
    auto const outputs = payout_outputs(success.coinbase_tx_outputs, template_.coinbase_value);
    if ( ! outputs) return fail("invalid payout outputs");
    // The pool wrote its coinbase tag after the head this node sent. The job
    // declares that prefix exactly: the pool's outputs are built over it.
    auto const& prefix = success.coinbase_prefix;
    if (prefix.size() < script_head_.size()
        || ! std::equal(script_head_.begin(), script_head_.end(), prefix.begin())) {
        return fail("payout coinbase_prefix does not start with the coinbase script head");
    }
    work_ = mining::make_payout_work(template_, *outputs, request_id_,
        channel_.extranonce_prefix, channel_.extranonce_size, prefix,
        version, sequence, locktime);
    if ( ! work_) return fail("payout coinbase or template exceeds mining limits");
    work_->upstream_channel_id = channel_.channel_id;
    work_->upstream_target = channel_.target;
    if (verification_) return verify_payout(success);
    return declare_work(token_);
}

jd_declaration::result jd_declaration::verify_payout(request_payout_outputs_success const& success) {
    // A second node, which did not issue the token, recomputes the outputs
    // (CHIP-2026-12 0x5052 VerifyPayoutOutputs). Downstream miners get none
    // of them, and the pool gets no job, until both answers agree.
    auto message = payout_request<verify_payout_outputs>(request_id_, token_,
        template_, script_head_);
    message.user_identifier = identity_;
    if (message.serialized_size() > jd_message_max_payload) {
        return fail("payout verification exceeds the local frame limit");
    }
    payout_ = success;
    unverified_work_ = std::exchange(work_, std::nullopt);
    state_ = state::verifying;
    result out;
    out.verify = frame(message);
    out.progress = true;
    return out;
}

jd_declaration::result jd_declaration::process_verify(message_header const& header, byte_span payload) {
    if (header.channel_msg()) return fail("unexpected payout verification message or direction");
    if (state_ != state::verifying) return fail("unexpected payout verification response");
    // Outputs above one B0_64K field come first as PayoutOutputs.Chunk, as
    // from the pool, once the verify node granted 0x4C54.
    if (header.msg_type == payout_outputs_chunk::message_type) {
        if ( ! verify_large_templates_) return fail("payout verification chunk without 0x4C54");
        auto const message = parse<payout_outputs_chunk>(payload);
        if ( ! message || message->request_id != request_id_) {
            return fail("invalid payout verification chunk");
        }
        return append_chunk(verify_chunks_, verify_chunk_count_, message->chunk);
    }
    if (header.msg_type == verify_payout_outputs_success::message_type) {
        auto message = parse<verify_payout_outputs_success>(payload);
        if ( ! message || message->request_id != request_id_) {
            return fail("invalid payout verification success");
        }
        if (restart_) return retry_allocation();
        if ( ! fits_coinbase(verify_chunks_, message->coinbase_tx_outputs)) {
            return fail("verified payout outputs exceed the consensus coinbase size");
        }
        message->coinbase_tx_outputs.insert(message->coinbase_tx_outputs.begin(),
            verify_chunks_.begin(), verify_chunks_.end());
        clear_chunks();
        if ( ! message->same_outputs(*payout_)) {
            return fail("the verify node computed other payout outputs than the pool");
        }
        payout_.reset();
        work_ = std::exchange(unverified_work_, std::nullopt);
        // A SetTarget that arrived while verifying applies to this job.
        work_->upstream_target = channel_.target;
        return declare_work(token_);
    }
    if (header.msg_type == verify_payout_outputs_error::message_type) {
        auto const message = parse<verify_payout_outputs_error>(payload);
        if ( ! message || message->request_id != request_id_) {
            return fail("invalid payout verification error");
        }
        if (restart_) return retry_allocation();
        // The node limits verify requests, does not hold the payout anchor of
        // this token yet, or saw it move. None of these says the outputs are
        // wrong, and each passes by itself: declare again after a wait.
        auto const& code = message->error_code;
        if (code == error_verify_rate_limited || code == error_unknown_anchor
            || code == error_stale_payout_outputs) {
            return defer();
        }
        return fail("payout outputs verification refused: " + code);
    }
    return fail("unexpected payout verification message");
}

jd_declaration::result jd_declaration::refuse_payout(request_payout_outputs_error const& error) {
    // A token allocated before the latest notice is the race that notice describes.
    if (error.error_code == error_stale_payout_outputs) {
        if (token_epoch_ < notice_epoch_) return retry_allocation();
        // With no notice, the token is on the pool's current share and the
        // request names another block than the pool's own template: the
        // pool's node and this one are not on the same tip. That happens at
        // every new block, to whichever of the two hears of it last, and it
        // ends when that one catches up. Asking again at once gets the same
        // answer, and it is not a refusal of this client, so the attempt
        // ends here and the owner starts another after a wait.
        return defer();
    }
    return fail("payout outputs refused: " + error.error_code);
}

jd_declaration::result jd_declaration::process_payout(jd_peer peer,
    message_header const& header, byte_span payload) {
    if (peer != jd_peer::declaration || header.channel_msg()) {
        return fail("unexpected payout message or direction");
    }
    if (state_ != state::requesting) return fail("unexpected payout response");
    if (header.msg_type == payout_outputs_chunk::message_type) {
        if ( ! large_templates_) return fail("payout chunk without 0x4C54");
        auto const message = parse<payout_outputs_chunk>(payload);
        if ( ! message || message->request_id != request_id_) return fail("invalid payout chunk");
        return append_chunk(payout_chunks_, payout_chunk_count_, message->chunk);
    }
    if (header.msg_type == request_payout_outputs_success::message_type) {
        auto message = parse<request_payout_outputs_success>(payload);
        if ( ! message || message->request_id != request_id_) return fail("invalid payout outputs success");
        if (restart_) return retry_allocation();
        if ( ! fits_coinbase(payout_chunks_, message->coinbase_tx_outputs)) {
            return fail("payout outputs exceed the consensus coinbase size");
        }
        message->coinbase_tx_outputs.insert(message->coinbase_tx_outputs.begin(),
            payout_chunks_.begin(), payout_chunks_.end());
        clear_chunks();
        return accept_payout(*message);
    }
    if (header.msg_type == request_payout_outputs_error::message_type) {
        auto const message = parse<request_payout_outputs_error>(payload);
        if ( ! message || message->request_id != request_id_) return fail("invalid payout outputs error");
        if (restart_) return retry_allocation();
        return refuse_payout(*message);
    }
    return fail("unexpected payout message");
}

jd_declaration::result jd_declaration::supply(std::vector<uint32_t> const& positions) {
    // A stale notice can set restart_ while this declaration is still open on
    // the JDS, which is waiting for these transactions. The reply is sent
    // anyway; DeclareMiningJob.Success and .Error call retry_allocation().
    provide_missing_transactions_success response;
    response.request_id = request_id_;
    std::vector<bool> supplied(transactions_.size(), false);
    // Only the named transactions are on the wire. The retained template may
    // be as large as the block's ABLA limit; one message may not exceed the
    // U24 frame: the request id, the SEQ0_64K count, and a B0_16M length
    // before each transaction.
    size_t size = 4 + 2;
    bool partial = false;
    for (auto const index : positions) {
        if (index >= transactions_.size() || supplied[index]) {
            return fail("invalid missing transaction position");
        }
        supplied[index] = true;
        auto const& transaction = transactions_[index];
        if (3 + transaction.size() > jd_frame_max_payload - size) {
            // With 0x4C54 the reply carries the longest prefix that fits and
            // the JDS asks again for the rest. A BCH transaction is at most
            // 1,000,000 bytes, so the prefix is never empty for a valid block.
            if (large_templates_ && ! response.transaction_list.empty()) {
                partial = true;
                break;
            }
            return fail("ProvideMissingTransactions.Success exceeds the SV2 frame maximum");
        }
        size += 3 + transaction.size();
        response.transaction_list.push_back(transaction);
    }
    result out;
    out.declaration = frame(response);
    // A complete reply does not renew the declaration's response deadline.
    // A prefix does: the JDS has to ask again, and every round of a large
    // template would otherwise share one deadline.
    out.progress = partial;
    return out;
}

jd_declaration::result jd_declaration::process(jd_peer peer,
    message_header const& header, byte_span payload) {
    // Without 0x4C54, received JD messages stay within 1 MiB. With it, a frame
    // may use the full U24 length. Outbound frames are checked when built.
    // The JDS and the verify node each grant it on their own connection.
    bool const large = peer == jd_peer::verify ? verify_large_templates_ : large_templates_;
    size_t const inbound_cap = large ? jd_frame_max_payload : jd_message_max_payload;
    if (header.msg_length != payload.size() || payload.size() > inbound_cap) {
        return fail("invalid declaration frame length");
    }
    // A replaced declaration's reply can arrive after the next start().
    // Ignore it and leave the declaration now in flight alone.
    if (auto const id = reply_request_id(peer, header, payload); id && retired(*id)) {
        spdlog::debug("[sv2 jd] ignoring reply type {} for retired request {}",
            static_cast<unsigned>(header.msg_type), *id);
        return {};
    }
    if (header.extension() == requested_payout_outputs_extension) {
        if (peer == jd_peer::verify) return process_verify(header, payload);
        if ( ! payout_outputs_) return {};
        if (header.channel_msg() || peer != jd_peer::declaration) {
            return fail("unexpected payout message or direction");
        }
        if (header.msg_type == payout_outputs_stale::message_type) return note_stale(payload);
        return process_payout(peer, header, payload);
    }
    if (header.extension() == large_templates_extension) {
        if ( ! large_templates_) return {};
        if (header.channel_msg() || peer != jd_peer::declaration) {
            return fail("unexpected large template message or direction");
        }
        if ( ! full_template_ && (header.msg_type == declare_mining_job_transactions::message_type
            || header.msg_type == provide_missing_transactions_positions::message_type
            || header.msg_type == declare_mining_job_coinbase_suffix::message_type)) {
            return fail("coinbase-only connection received a full-template message");
        }
        if (header.msg_type == allocate_mining_job_token_coinbase_outputs::message_type) {
            if (state_ != state::allocating) return fail("unexpected coinbase output chunk");
            auto const message = parse<allocate_mining_job_token_coinbase_outputs>(payload);
            if ( ! message || message->request_id != request_id_) {
                return fail("invalid coinbase output chunk");
            }
            return append_chunk(allocation_chunks_, allocation_chunk_count_, message->chunk);
        }
        if (header.msg_type != provide_missing_transactions_positions::message_type) {
            return fail("unexpected large template message or direction");
        }
        if (state_ != state::declaring) return fail("unexpected missing transaction request");
        auto const message = parse<provide_missing_transactions_positions>(payload);
        if ( ! message || message->request_id != request_id_) {
            return fail("invalid missing transaction request");
        }
        return supply(message->unknown_tx_position_list);
    }
    if (header.extension() != 0) return {};
    if (state_ == state::failed || ! pending()) return fail("unexpected declaration response");
    if (state_ == state::allocating && peer == jd_peer::declaration && ! header.channel_msg()
        && header.msg_type == allocate_mining_job_token_success::message_type) {
        auto const allocation = parse<allocate_mining_job_token_success>(payload);
        if ( ! allocation || allocation->request_id != request_id_ || allocation->mining_job_token.empty()) {
            return fail("invalid token allocation response");
        }
        // The notice arrived while this token was being allocated, so the token
        // is already stale. Ask for another before requesting outputs.
        if (restart_) return retry_allocation();
        if ( ! fits_coinbase(allocation_chunks_, allocation->coinbase_tx_outputs)) {
            return fail("coinbase outputs exceed the consensus coinbase size");
        }
        data_chunk outputs_bytes = std::move(allocation_chunks_);
        outputs_bytes.insert(outputs_bytes.end(), allocation->coinbase_tx_outputs.begin(),
            allocation->coinbase_tx_outputs.end());
        clear_chunks();
        if (payout_outputs_) {
            return request_payout(allocation->mining_job_token, outputs_bytes.size());
        }
        auto const outputs = pool_outputs(outputs_bytes, template_.coinbase_value);
        if ( ! outputs) return fail("invalid pool coinbase outputs");
        work_ = mining::make_declared_work(template_, *outputs, request_id_,
            channel_.extranonce_prefix, channel_.extranonce_size);
        if ( ! work_) return fail("declared coinbase or template exceeds mining limits");
        work_->upstream_channel_id = channel_.channel_id;
        work_->upstream_target = channel_.target;
        return declare_work(allocation->mining_job_token);
    }
    if (state_ == state::declaring && peer == jd_peer::declaration && ! header.channel_msg()) {
        if (header.msg_type == declare_mining_job_error::message_type) {
            auto const message = parse<declare_mining_job_error>(payload);
            if ( ! message || message->request_id != request_id_) return fail("invalid declaration refusal");
            if (restart_) return retry_allocation();
            // The pool's node left this tip between its payout answer and
            // the declaration, or could not check the template just now.
            // The same race as a stale payout answer.
            if (later(message->error_code)) return defer();
            return fail("JDS refused the local template: " + message->error_code);
        }
        if (header.msg_type == declare_mining_job_success::message_type) {
            auto const message = parse<declare_mining_job_success>(payload);
            if ( ! message || message->request_id != request_id_ || message->new_mining_job_token.empty()) {
                return fail("invalid declaration success");
            }
            if (restart_) return retry_allocation();
            return install(message->new_mining_job_token);
        }
        if (header.msg_type == provide_missing_transactions::message_type) {
            auto const message = parse<provide_missing_transactions>(payload);
            if ( ! message || message->request_id != request_id_) {
                return fail("invalid missing transaction request");
            }
            return supply(std::vector<uint32_t>(message->unknown_tx_position_list.begin(),
                message->unknown_tx_position_list.end()));
        }
    }
    if (state_ == state::installing && peer == jd_peer::mining && header.channel_msg()) {
        if (header.msg_type == set_custom_mining_job_error::message_type) {
            auto const message = parse<set_custom_mining_job_error>(payload);
            if ( ! message || message->request_id != request_id_ || message->channel_id != channel_.channel_id) {
                return fail("invalid custom job refusal");
            }
            if (restart_) return retry_allocation();
            if (later(message->error_code)) return defer();
            return fail("pool refused the local custom job: " + message->error_code);
        }
        if (header.msg_type == set_custom_mining_job_success::message_type) {
            auto const message = parse<set_custom_mining_job_success>(payload);
            if ( ! message || message->request_id != request_id_ || message->channel_id != channel_.channel_id) {
                return fail("invalid custom job success");
            }
            if (restart_) return retry_allocation();
            work_->upstream_job_id = message->job_id;
            work_->upstream_accepted = true;
            state_ = state::accepted;
            transactions_.clear();
            result out;
            out.progress = true;
            out.accepted = true;
            return out;
        }
    }
    return fail("unexpected declaration message or direction");
}

} // namespace kth::node::sv2
