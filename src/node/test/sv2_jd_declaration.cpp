// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <kth/domain/chain/token_data.hpp>
#include <kth/domain/chain/transaction.hpp>
#include <kth/domain/message/transaction.hpp>
#include <kth/domain/machine/operation.hpp>
#include <kth/infrastructure/machine/number.hpp>
#include <kth/infrastructure/utility/endian.hpp>
#include <kth/node/sv2/connection.hpp>
#include <kth/node/sv2/jd_declaration.hpp>
#include <kth/node/sv2/primitives.hpp>
#include <kth/node/user_agent.hpp>

using namespace kth;
using namespace kth::node::sv2;

namespace {

template <typename Message>
constexpr uint16_t extension() {
    return framed_extension_type<Message>();
}

template <typename Message>
Message decode(data_chunk const& frame) {
    byte_reader source(frame);
    auto const header = message_header::from_data(source);
    REQUIRE(header);
    REQUIRE(header->extension_type == extension<Message>());
    REQUIRE(header->msg_type == Message::message_type);
    REQUIRE(header->msg_length == source.remaining_size());
    auto const message = Message::from_data(source);
    REQUIRE(message);
    REQUIRE(source.is_exhausted());
    return *message;
}

jd_declaration::result process(jd_declaration& state, jd_peer peer,
    uint16_t extension_type, uint8_t type, data_chunk const& payload) {
    return state.process(peer, {extension_type, type, static_cast<uint32_t>(payload.size())}, payload);
}

template <typename Message>
jd_declaration::result process(jd_declaration& state, jd_peer peer, Message const& message) {
    return process(state, peer, extension<Message>(), Message::message_type, to_data_chunk(message));
}

hash_digest target() {
    hash_digest value{};
    value.fill(0xff);
    value.back() = 0x42;
    return value;
}

open_extended_mining_channel_success channel() {
    return {1, 7, target(), jd_session::min_extranonce_size, {0xa1, 0xb2}, 9};
}

domain::chain::output::list outputs() {
    short_hash hash{};
    hash.fill(0x42);
    return {{0, domain::chain::script(
        domain::chain::script::to_pay_public_key_hash_pattern(hash)), std::nullopt},
        {0, domain::chain::script(data_chunk{0x6a, 0x01, 0x42}, false), std::nullopt}};
}

data_chunk output_bytes(domain::chain::output::list const& value) {
    size_t size = size_variable_integer(value.size());
    for (auto const& output : value) size += output.serialized_size(true);
    data_chunk bytes(size);
    byte_writer sink(bytes);
    REQUIRE(sink.write_size_little_endian(value.size()));
    for (auto const& output : value) REQUIRE(output.to_data(sink, true));
    return bytes;
}

domain::chain::output::list read_outputs(data_chunk const& bytes) {
    byte_reader source(bytes);
    auto const count = source.read_size_little_endian();
    REQUIRE(count);
    REQUIRE(*count <= 16);
    domain::chain::output::list value;
    for (size_t i = 0; i < *count; ++i) {
        auto output = domain::chain::output::from_data(source, true);
        REQUIRE(output);
        value.push_back(std::move(*output));
    }
    REQUIRE(source.is_exhausted());
    return value;
}

data_chunk transaction_bytes(transaction_const_ptr const& value) {
    return to_data_chunk(static_cast<domain::chain::transaction const&>(*value), true);
}

blockchain::mining_template mining_template() {
    blockchain::mining_template value{};
    value.version = 0x20000000u;
    value.height = 101;
    value.previous_block_hash.fill(0x24);
    value.bits = 0x207fffffu;
    value.min_time = 100;
    value.current_time = 101;
    value.coinbase_value = 5000000042;
    // ABLA's floor. The real limit is adaptive and comes with each template.
    value.size_limit = 32000000;
    value.sigchecks_limit = 640000;
    for (uint32_t id = 1; id <= 3; ++id) {
        auto paid = outputs();
        paid.resize(1);
        paid.front().set_value(id);
        if (id == 2) paid.front().set_token_data(domain::chain::make_fungible(null_hash, 7));
        value.selection.txs.push_back(std::make_shared<domain::message::transaction>(
            domain::chain::transaction{1, id, {}, std::move(paid)}));
    }
    std::sort(value.selection.txs.begin(), value.selection.txs.end(), [](auto const& left, auto const& right) {
        auto const a = left->hash();
        auto const b = right->hash();
        return std::lexicographical_compare(a.rbegin(), a.rend(), b.rbegin(), b.rend());
    });
    for (auto const& transaction : value.selection.txs) {
        value.selection.total_size += transaction_bytes(transaction).size();
    }
    return value;
}

allocate_mining_job_token_success allocation(uint32_t id = 1) {
    return {id, {1, 2, 3}, output_bytes(outputs())};
}

void require_failure(jd_declaration& state, jd_declaration::result const& result) {
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.mining.empty());
    REQUIRE(result.declaration.empty());
    REQUIRE(result.verify.empty());
    REQUIRE_FALSE(result.progress);
    REQUIRE_FALSE(result.accepted);
    REQUIRE_FALSE(state.pending());
    REQUIRE_FALSE(state.work());
}

jd_declaration allocating(bool full = true) {
    jd_declaration state("account.worker", full);
    auto const result = state.start(mining_template(), channel());
    REQUIRE(result.error.empty());
    REQUIRE(result.progress);
    REQUIRE(state.pending());
    REQUIRE(result.mining.empty());
    auto const request = decode<allocate_mining_job_token>(result.declaration);
    REQUIRE(request.request_id == 1);
    REQUIRE(request.user_identifier == "account.worker");
    return state;
}

jd_declaration declaring() {
    auto state = allocating();
    auto const result = process(state, jd_peer::declaration, allocation());
    REQUIRE(result.error.empty());
    REQUIRE(result.progress);
    REQUIRE_FALSE(result.declaration.empty());
    return state;
}

jd_declaration installing(bool full = true) {
    auto state = allocating(full);
    auto result = process(state, jd_peer::declaration, allocation());
    if (full) result = process(state, jd_peer::declaration, declare_mining_job_success{1, {9, 8}});
    REQUIRE(result.error.empty());
    REQUIRE(result.progress);
    REQUIRE_FALSE(result.mining.empty());
    return state;
}

jd_declaration requesting(bool full = true) {
    jd_declaration state("account.worker", full);
    state.use_payout_outputs(true);
    auto const started = state.start(mining_template(), channel());
    REQUIRE(started.error.empty());
    REQUIRE(decode<allocate_mining_job_token>(started.declaration).request_id == 1);
    auto const allocated = process(state, jd_peer::declaration, allocation());
    REQUIRE(allocated.error.empty());
    REQUIRE(allocated.mining.empty());
    REQUIRE(allocated.progress);
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
    REQUIRE(decode<request_payout_outputs>(allocated.declaration).request_id == 1);
    return state;
}

domain::chain::output::list paid_outputs(bool larger_first = false) {
    domain::chain::output low{1, domain::chain::script(data_chunk{0x51}, false), std::nullopt};
    domain::chain::output high{mining_template().coinbase_value - 1,
        domain::chain::script(data_chunk{0x52}, false), std::nullopt};
    if (larger_first) return {std::move(high), std::move(low)};
    return {std::move(low), std::move(high)};
}

// The coinbase_script_head the declaration sends for request `id` on
// mining_template().
data_chunk script_head(uint32_t id) {
    auto const head = node::mining::payout_coinbase_script_head(mining_template().height, id);
    REQUIRE(head);
    return *head;
}

// The pool's answer: that head, then one push of a share-chain coinbase tag.
data_chunk answered_prefix(uint32_t id) {
    std::string_view const tag = "P2Poolv2\x0f" "Unknown\x0f" "Knuth 1.5.2\x0f" "q7x2k8";
    auto prefix = script_head(id);
    prefix.push_back(uint8_t(tag.size()));
    prefix.insert(prefix.end(), tag.begin(), tag.end());
    return prefix;
}

request_payout_outputs_success payout_success(uint32_t id,
    domain::chain::output::list const& paid, bool exact) {
    request_payout_outputs_success success;
    success.request_id = id;
    success.flags = exact ? exact_outputs_flag : 0;
    success.coinbase_tx_version = exact ? 2u : 0u;
    success.coinbase_tx_input_sequence = exact ? 0xfffffffeu : 0u;
    success.coinbase_tx_locktime = exact ? 100u : 0u;
    success.coinbase_tx_outputs = output_bytes(paid);
    success.coinbase_prefix = answered_prefix(id);
    return success;
}

domain::chain::transaction declared_coinbase(data_chunk const& prefix, data_chunk const& suffix) {
    auto const upstream = channel();
    auto raw = prefix;
    raw.insert(raw.end(), upstream.extranonce_prefix.begin(), upstream.extranonce_prefix.end());
    raw.insert(raw.end(), upstream.extranonce_size, uint8_t{0});
    raw.insert(raw.end(), suffix.begin(), suffix.end());
    byte_reader source(raw);
    auto tx = domain::chain::transaction::from_data(source, true);
    REQUIRE(tx);
    REQUIRE(source.is_exhausted());
    return std::move(*tx);
}

template <typename Message, typename Factory>
void refuse_incomplete(Message const& message, jd_peer peer, Factory factory) {
    auto const bytes = to_data_chunk(message);
    for (size_t size = 0; size < bytes.size(); ++size) {
        CAPTURE(Message::message_type, size);
        auto state = factory();
        data_chunk const partial(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size));
        require_failure(state, process(state, peer, extension<Message>(), Message::message_type, partial));
    }
    auto state = factory();
    auto trailing = bytes;
    trailing.push_back(0);
    require_failure(state, process(state, peer, extension<Message>(), Message::message_type, trailing));
}

// One non-coinbase transaction whose script is `script_size` raw bytes.
// The declaration's hash list stays one id; the missing-transaction reply
// carries the script.
blockchain::mining_template template_with_script(size_t script_size) {
    auto value = mining_template();
    auto paid = outputs();
    paid.resize(1);
    paid.front().set_value(1);
    paid.front().set_script(domain::chain::script(data_chunk(script_size, 0x51), false));
    value.selection.txs = {std::make_shared<domain::message::transaction>(
        domain::chain::transaction{1, 1, {}, std::move(paid)})};
    value.selection.total_size = transaction_bytes(value.selection.txs.front()).size();
    return value;
}

// `count` distinct transactions, each paying one output of `script_size`
// raw script bytes (none when zero).
blockchain::mining_template template_with_transactions(size_t count, size_t script_size = 0) {
    auto value = mining_template();
    value.selection.txs.clear();
    value.selection.total_size = 0;
    value.selection.txs.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        domain::chain::output::list paid;
        if (script_size != 0) {
            paid = outputs();
            paid.resize(1);
            paid.front().set_value(1);
            paid.front().set_script(domain::chain::script(data_chunk(script_size, 0x51), false));
        }
        value.selection.txs.push_back(std::make_shared<domain::message::transaction>(
            domain::chain::transaction{1, static_cast<uint32_t>(index), {}, std::move(paid)}));
        value.selection.total_size += transaction_bytes(value.selection.txs.back()).size();
    }
    return value;
}

// The complete frames one result carries, in order.
std::vector<data_chunk> split_frames(data_chunk const& bytes) {
    std::vector<data_chunk> frames;
    for (size_t offset = 0; offset < bytes.size();) {
        REQUIRE(bytes.size() - offset >= message_header::size);
        byte_reader source(byte_span(bytes).subspan(offset, message_header::size));
        auto const header = message_header::from_data(source);
        REQUIRE(header);
        auto const size = message_header::size + size_t{header->msg_length};
        REQUIRE(size <= bytes.size() - offset);
        frames.emplace_back(bytes.begin() + offset, bytes.begin() + offset + size);
        offset += size;
    }
    return frames;
}

} // namespace

TEST_CASE("sv2 JD modes install the same local template and whole-revenue pool coinbase", "[sv2 jd]") {
    for (bool const full : {false, true}) {
        CAPTURE(full);
        auto const tmpl = mining_template();
        auto const upstream = channel();
        auto state = allocating(full);
        auto result = process(state, jd_peer::declaration, allocation());
        REQUIRE(result.error.empty());
        REQUIRE(result.progress);
        REQUIRE_FALSE(result.accepted);
        REQUIRE(state.pending());
        REQUIRE(state.work());
        auto const declared_prefix = state.work()->coinbase_tx_prefix;
        auto const declared_suffix = state.work()->coinbase_tx_suffix;
        if (full) {
            REQUIRE(result.mining.empty());
            auto const declaration = decode<declare_mining_job>(result.declaration);
            REQUIRE(declaration.request_id == 1);
            REQUIRE(declaration.mining_job_token == data_chunk{1, 2, 3});
            REQUIRE(declaration.version == tmpl.version);
            REQUIRE(declaration.coinbase_tx_prefix == declared_prefix);
            REQUIRE(declaration.coinbase_tx_suffix == declared_suffix);
            REQUIRE(declaration.excess_data.empty());
            REQUIRE(declaration.wtxid_list.size() == tmpl.selection.txs.size());
            for (size_t i = 0; i < tmpl.selection.txs.size(); ++i) {
                REQUIRE(declaration.wtxid_list[i] == tmpl.selection.txs[i]->hash());
            }
            auto const missing = process(state, jd_peer::declaration, provide_missing_transactions{1, {2, 0}});
            REQUIRE(missing.error.empty());
            REQUIRE_FALSE(missing.progress);
            REQUIRE(missing.mining.empty());
            auto const response = decode<provide_missing_transactions_success>(missing.declaration);
            REQUIRE(response.request_id == 1);
            REQUIRE(response.transaction_list == std::vector<data_chunk>{
                transaction_bytes(tmpl.selection.txs[2]), transaction_bytes(tmpl.selection.txs[0])});
            auto const second = process(state, jd_peer::declaration, provide_missing_transactions{1, {1}});
            REQUIRE(second.error.empty());
            REQUIRE_FALSE(second.progress);
            REQUIRE(decode<provide_missing_transactions_success>(second.declaration).transaction_list
                == std::vector<data_chunk>{transaction_bytes(tmpl.selection.txs[1])});
            result = process(state, jd_peer::declaration, declare_mining_job_success{1, {9, 8}});
            REQUIRE(result.error.empty());
            REQUIRE(result.progress);
        }
        REQUIRE(result.declaration.empty());
        auto const custom = decode<set_custom_mining_job>(result.mining);
        REQUIRE(custom.channel_id == upstream.channel_id);
        REQUIRE(custom.request_id == 1);
        REQUIRE(custom.mining_job_token == (full ? data_chunk{9, 8} : data_chunk{1, 2, 3}));
        REQUIRE(custom.version == tmpl.version);
        REQUIRE(custom.prev_hash == tmpl.previous_block_hash);
        REQUIRE(custom.ntime_start == tmpl.current_time);
        REQUIRE(custom.nbits == tmpl.bits);
        REQUIRE(custom.coinbase_tx_version == 1);
        REQUIRE(custom.coinbase_tx_input_sequence == 0xffffffffu);
        REQUIRE(custom.coinbase_tx_locktime == 0);
        REQUIRE(custom.coinbase_prefix == state.work()->coinbase_prefix);
        REQUIRE(custom.coinbase_tx_outputs == state.work()->coinbase_tx_outputs);
        REQUIRE(custom.merkle_path == state.work()->merkle_path);
        auto const height = infrastructure::machine::number::from_int(static_cast<int64_t>(tmpl.height));
        REQUIRE(height);
        auto const bip34 = domain::machine::operation(height->data()).to_data();
        REQUIRE(custom.coinbase_prefix.size() >= bip34.size());
        REQUIRE(std::equal(bip34.begin(), bip34.end(), custom.coinbase_prefix.begin()));
        auto expected_outputs = outputs();
        expected_outputs.front().set_value(tmpl.coinbase_value);
        REQUIRE(read_outputs(custom.coinbase_tx_outputs) == expected_outputs);
        auto coinbase = declared_prefix;
        coinbase.insert(coinbase.end(), upstream.extranonce_prefix.begin(), upstream.extranonce_prefix.end());
        coinbase.insert(coinbase.end(), upstream.extranonce_size, uint8_t{0x5a});
        coinbase.insert(coinbase.end(), declared_suffix.begin(), declared_suffix.end());
        byte_reader source(coinbase);
        auto const transaction = domain::chain::transaction::from_data(source, true);
        REQUIRE(transaction);
        REQUIRE(source.is_exhausted());
        REQUIRE(transaction->outputs() == expected_outputs);
        auto const accepted = process(state, jd_peer::mining,
            set_custom_mining_job_success{upstream.channel_id, custom.request_id, 123});
        REQUIRE(accepted.error.empty());
        REQUIRE(accepted.progress);
        REQUIRE(accepted.accepted);
        REQUIRE(accepted.mining.empty());
        REQUIRE(accepted.declaration.empty());
        REQUIRE_FALSE(state.pending());
        REQUIRE(state.work());
        REQUIRE(state.work()->upstream_job_id == 123);
        REQUIRE(state.work()->upstream_channel_id == upstream.channel_id);
        REQUIRE(state.work()->upstream_target == upstream.target);
        REQUIRE(state.work()->upstream_extranonce_prefix == upstream.extranonce_prefix);
        REQUIRE(state.work()->upstream_extranonce_size == upstream.extranonce_size);
        REQUIRE(state.work()->coinbase_tx_prefix == declared_prefix);
        REQUIRE(state.work()->coinbase_tx_suffix == declared_suffix);
        auto next = tmpl;
        ++next.current_time;
        auto const restarted = state.start(next, upstream);
        REQUIRE(restarted.error.empty());
        REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id == 2);
        REQUIRE(state.pending());
    }
}

TEST_CASE("sv2 JD refuses unusable token outputs before any declaration or custom job", "[sv2 jd]") {
    for (unsigned variant = 0; variant < 11; ++variant) {
        CAPTURE(variant);
        auto state = allocating();
        auto response = allocation();
        if (variant == 0) ++response.request_id;
        if (variant == 1) response.mining_job_token.clear();
        if (variant == 2) response.coinbase_tx_outputs.clear();
        if (variant == 3) response.coinbase_tx_outputs = {0};
        if (variant == 4) response.coinbase_tx_outputs.push_back(0);
        if (variant == 5) {
            response.coinbase_tx_outputs.erase(response.coinbase_tx_outputs.begin());
            response.coinbase_tx_outputs.insert(response.coinbase_tx_outputs.begin(), {0xfd, 2, 0});
        }
        if (variant >= 6) {
            auto paid = outputs();
            if (variant == 6) paid.front().set_value(1);
            if (variant == 7) paid.back().set_value(1);
            if (variant == 8) paid.front().set_token_data(domain::chain::make_fungible(null_hash, 1));
            response.coinbase_tx_outputs = output_bytes(paid);
            if (variant == 9) response.coinbase_tx_outputs.pop_back();
            if (variant == 10) response.coinbase_tx_outputs = {1, 0};
        }
        require_failure(state, process(state, jd_peer::declaration, response));
        auto const repeated = state.start(mining_template(), channel());
        require_failure(state, repeated);
    }
    refuse_incomplete(allocation(), jd_peer::declaration, [] { return allocating(); });
}

TEST_CASE("sv2 JD declarations preserve every grant from the requested minimum to 32 bytes", "[sv2 jd]") {
    for (bool const full : {false, true}) {
        for (uint16_t size = 8; size <= 32; ++size) {
            CAPTURE(full, size);
            auto upstream = channel();
            upstream.extranonce_size = size;
            upstream.extranonce_prefix.assign(std::min<size_t>(4, 32 - size), 0x42);
            jd_declaration state("worker", full);
            auto result = state.start(mining_template(), upstream);
            REQUIRE(result.error.empty());
            REQUIRE(result.progress);
            result = process(state, jd_peer::declaration, allocation());
            REQUIRE(result.error.empty());
            REQUIRE(state.work());
            REQUIRE(state.work()->upstream_extranonce_size == size);
            REQUIRE(state.work()->upstream_extranonce_prefix == upstream.extranonce_prefix);
            if (full) {
                auto const declaration = decode<declare_mining_job>(result.declaration);
                REQUIRE(declaration.coinbase_tx_prefix == state.work()->coinbase_tx_prefix);
                REQUIRE(declaration.coinbase_tx_suffix == state.work()->coinbase_tx_suffix);
                result = process(state, jd_peer::declaration, declare_mining_job_success{1, {9}});
                REQUIRE(result.error.empty());
            }
            auto const custom = decode<set_custom_mining_job>(result.mining);
            REQUIRE(custom.coinbase_prefix == state.work()->coinbase_prefix);
            REQUIRE(custom.coinbase_tx_outputs == state.work()->coinbase_tx_outputs);
            auto const accepted = process(state, jd_peer::mining,
                set_custom_mining_job_success{upstream.channel_id, custom.request_id, 123});
            REQUIRE(accepted.error.empty());
            REQUIRE(accepted.accepted);
            REQUIRE(state.work()->upstream_extranonce_size == size);
            REQUIRE(state.work()->upstream_extranonce_prefix == upstream.extranonce_prefix);
        }
    }
}

TEST_CASE("sv2 JD bounds local input and refuses replacing an outstanding declaration", "[sv2 jd]") {
    for (auto const& identity : {std::string{}, std::string(256, 'x')}) {
        jd_declaration state(identity, true);
        require_failure(state, state.start(mining_template(), channel()));
    }
    for (unsigned variant = 0; variant < 4; ++variant) {
        CAPTURE(variant);
        auto upstream = channel();
        if (variant == 0) upstream.group_channel_id = upstream.channel_id;
        if (variant == 1) --upstream.extranonce_size;
        if (variant == 2) upstream.extranonce_prefix.resize(33 - upstream.extranonce_size);
        if (variant == 3) upstream.target.fill(0);
        jd_declaration state("worker", true);
        require_failure(state, state.start(mining_template(), upstream));
    }
    for (unsigned variant = 0; variant < 3; ++variant) {
        CAPTURE(variant);
        auto tmpl = mining_template();
        if (variant == 0) tmpl.selection.txs.front().reset();
        if (variant == 1) tmpl.selection.txs.resize(65536, tmpl.selection.txs.front());
        // The kept transactions are bounded by the template's own consensus
        // size limit (ABLA), so a template whose transactions exceed it fails.
        if (variant == 2) tmpl.size_limit = 1;
        jd_declaration state("worker", true);
        auto const result = state.start(std::move(tmpl), channel());
        require_failure(state, result);
        if (variant == 2) {
            REQUIRE(result.error.find("consensus block size limit") != std::string::npos);
        }
    }
    auto pending = allocating();
    require_failure(pending, pending.start(mining_template(), channel()));
    auto failed = jd_declaration("", true);
    require_failure(failed, failed.start(mining_template(), channel()));
    require_failure(failed, failed.start(mining_template(), channel()));

    auto const large = [] {
        auto tmpl = mining_template();
        tmpl.selection.txs.resize(32768, tmpl.selection.txs.front());
        tmpl.selection.total_size = 0;
        for (auto const& transaction : tmpl.selection.txs) {
            tmpl.selection.total_size += transaction_bytes(transaction).size();
        }
        return tmpl;
    };
    // 32768 ids are past the old 1 MiB payload cap and under the U24 frame
    // maximum. The raw transactions stay inside the retention bound, so the
    // declaration is sent.
    jd_declaration full("worker", true);
    auto const full_start = full.start(large(), channel());
    REQUIRE(full_start.error.empty());
    REQUIRE(full_start.progress);
    auto const declared = process(full, jd_peer::declaration, allocation());
    REQUIRE(declared.error.empty());
    REQUIRE(declared.progress);
    auto const job = decode<declare_mining_job>(declared.declaration);
    REQUIRE(job.request_id == 1);
    REQUIRE(job.wtxid_list.size() == 32768);
    REQUIRE(job.serialized_size() > jd_message_max_payload);
    REQUIRE(job.serialized_size() <= jd_frame_max_payload);
    jd_declaration coinbase_only("worker", false);
    REQUIRE(coinbase_only.start(large(), channel()).error.empty());
    auto const installed = process(coinbase_only, jd_peer::declaration, allocation());
    REQUIRE(installed.error.empty());
    REQUIRE(installed.declaration.empty());
    REQUIRE_FALSE(installed.mining.empty());

    // A limit below the retained transactions is refused before allocation:
    // the template could never be answered within its own consensus limit.
    auto tiny = mining_template();
    tiny.size_limit = 1;
    jd_declaration refused("worker", true);
    auto const refused_start = refused.start(tiny, channel());
    require_failure(refused, refused_start);
    REQUIRE(refused_start.error.find("consensus block size limit") != std::string::npos);

    // A limit that holds the transactions but not the coinbase as well is
    // refused when the coinbase is built from the allocation.
    auto small = mining_template();
    small.size_limit = small.selection.total_size;
    jd_declaration state("worker", true);
    REQUIRE(state.start(small, channel()).error.empty());
    require_failure(state, process(state, jd_peer::declaration, allocation()));
}

TEST_CASE("sv2 JD keeps unknown extensions inert and all core frame directions strict", "[sv2 jd]") {
    auto state = allocating();
    auto const ignored = process(state, jd_peer::declaration, 0x4000, 0x51, {1, 2, 3});
    REQUIRE(ignored.error.empty());
    REQUIRE(ignored.mining.empty());
    REQUIRE(ignored.declaration.empty());
    REQUIRE_FALSE(ignored.progress);
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
    for (unsigned variant = 0; variant < 5; ++variant) {
        CAPTURE(variant);
        auto current = allocating();
        auto const bytes = to_data_chunk(allocation());
        if (variant == 0) require_failure(current, process(current, jd_peer::mining, allocation()));
        if (variant == 1) require_failure(current, process(current, jd_peer::declaration,
            message_header::channel_msg_flag, allocate_mining_job_token_success::message_type, bytes));
        if (variant == 2) require_failure(current, current.process(jd_peer::declaration,
            {0, allocate_mining_job_token_success::message_type, static_cast<uint32_t>(bytes.size() + 1)}, bytes));
        if (variant == 3) require_failure(current, process(current, jd_peer::declaration,
            0x4000, 0x51, data_chunk(jd_message_max_payload + 1, 0)));
        if (variant == 4) require_failure(current, process(current, jd_peer::declaration,
            declare_mining_job_success{1, {9}}));
    }
    jd_declaration idle("worker", true);
    require_failure(idle, process(idle, jd_peer::declaration, allocation()));
    auto accepted = installing();
    REQUIRE(process(accepted, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}).accepted);
    require_failure(accepted, process(accepted, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}));
}

TEST_CASE("sv2 JD declaration refusals and invalid missing transaction requests are terminal", "[sv2 jd]") {
    auto refused = declaring();
    auto const refusal = process(refused, jd_peer::declaration,
        declare_mining_job_error{1, "unknown-pool-policy", {1, 2}});
    require_failure(refused, refusal);
    REQUIRE(refusal.error.find("unknown-pool-policy") != std::string::npos);
    for (unsigned variant = 0; variant < 7; ++variant) {
        CAPTURE(variant);
        auto state = declaring();
        if (variant == 0) require_failure(state, process(state, jd_peer::declaration,
            declare_mining_job_error{2, "refused", {}}));
        if (variant == 1) require_failure(state, process(state, jd_peer::declaration,
            declare_mining_job_success{2, {9}}));
        if (variant == 2) require_failure(state, process(state, jd_peer::declaration,
            declare_mining_job_success{1, {}}));
        if (variant == 3) require_failure(state, process(state, jd_peer::mining,
            declare_mining_job_success{1, {9}}));
        if (variant == 4) require_failure(state, process(state, jd_peer::declaration,
            provide_missing_transactions{2, {0}}));
        if (variant == 5) require_failure(state, process(state, jd_peer::declaration,
            provide_missing_transactions{1, {0, 0}}));
        if (variant == 6) require_failure(state, process(state, jd_peer::declaration,
            provide_missing_transactions{1, {3}}));
    }
    refuse_incomplete(declare_mining_job_error{1, "refused", {1}}, jd_peer::declaration, declaring);
    refuse_incomplete(declare_mining_job_success{1, {9}}, jd_peer::declaration, declaring);
    refuse_incomplete(provide_missing_transactions{1, {0, 2}}, jd_peer::declaration, declaring);
    auto coinbase_only = installing(false);
    require_failure(coinbase_only, process(coinbase_only, jd_peer::declaration,
        provide_missing_transactions{1, {0}}));
}

TEST_CASE("sv2 JD custom job replies must match the channel request and direction", "[sv2 jd]") {
    auto refused = installing();
    auto const refusal = process(refused, jd_peer::mining, set_custom_mining_job_error{7, 1, "policy-refused"});
    require_failure(refused, refusal);
    REQUIRE(refusal.error.find("policy-refused") != std::string::npos);
    for (unsigned variant = 0; variant < 6; ++variant) {
        CAPTURE(variant);
        auto state = installing();
        if (variant == 0) require_failure(state, process(state, jd_peer::mining,
            set_custom_mining_job_success{8, 1, 123}));
        if (variant == 1) require_failure(state, process(state, jd_peer::mining,
            set_custom_mining_job_success{7, 2, 123}));
        if (variant == 2) require_failure(state, process(state, jd_peer::mining,
            set_custom_mining_job_error{8, 1, "refused"}));
        if (variant == 3) require_failure(state, process(state, jd_peer::mining,
            set_custom_mining_job_error{7, 2, "refused"}));
        if (variant == 4) require_failure(state, process(state, jd_peer::declaration,
            set_custom_mining_job_success{7, 1, 123}));
        if (variant == 5) require_failure(state, process(state, jd_peer::mining, 0,
            set_custom_mining_job_success::message_type, to_data_chunk(set_custom_mining_job_success{7, 1, 123})));
    }
    refuse_incomplete(set_custom_mining_job_success{7, 1, 123}, jd_peer::mining, [] { return installing(); });
    refuse_incomplete(set_custom_mining_job_error{7, 1, "refused"}, jd_peer::mining, [] { return installing(); });
}

TEST_CASE("sv2 JD takes the custom job target from the last SetTarget before its Success", "[sv2 jd]") {
    auto first_target = target();
    first_target.back() = 0x32;
    auto second_target = first_target;
    second_target.back() = 0x22;
    auto later_target = second_target;
    later_target.back() = 0x12;
    auto state = allocating();
    state.note_target(first_target);
    REQUIRE(process(state, jd_peer::declaration, allocation()).error.empty());
    REQUIRE(state.work());
    REQUIRE(state.work()->upstream_target == first_target);
    state.note_target(second_target);
    REQUIRE(state.work()->upstream_target == second_target);
    REQUIRE(process(state, jd_peer::declaration, declare_mining_job_success{1, {9}}).error.empty());
    // SetCustomMiningJob is sent. The pool has not read it yet, so a target
    // that arrives now is the one it gives the job.
    state.note_target(later_target);
    REQUIRE(state.work()->upstream_target == later_target);
    REQUIRE(process(state, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}).accepted);
    state.note_target(target());
    REQUIRE(state.work()->upstream_target == later_target);

    // Coinbase-only sends SetCustomMiningJob straight from the token.
    auto coinbase_only = installing(false);
    coinbase_only.note_target(later_target);
    REQUIRE(coinbase_only.work()->upstream_target == later_target);
    REQUIRE(process(coinbase_only, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}).accepted);
    coinbase_only.note_target(first_target);
    REQUIRE(coinbase_only.work()->upstream_target == later_target);
}

TEST_CASE("sv2 JD superseded declaration ignores a late reply and PushSolution follows full-template success", "[sv2 jd]") {
    jd_declaration fresh("worker", true);
    fresh.supersede();
    require_failure(fresh, process(fresh, jd_peer::declaration, allocation()));

    auto allocating_state = allocating();
    REQUIRE(allocating_state.has_template());
    REQUIRE(allocating_state.template_value().height == mining_template().height);
    REQUIRE_FALSE(allocating_state.can_push_solution());
    allocating_state.supersede();
    REQUIRE(allocating_state.has_template());
    REQUIRE_FALSE(allocating_state.pending());
    REQUIRE_FALSE(allocating_state.work());
    auto const late_allocation = process(allocating_state, jd_peer::declaration, allocation());
    REQUIRE(late_allocation.error.empty());
    REQUIRE(late_allocation.mining.empty());
    REQUIRE(late_allocation.declaration.empty());
    REQUIRE_FALSE(late_allocation.progress);
    REQUIRE_FALSE(allocating_state.pending());
    auto const restarted = allocating_state.start(mining_template(), channel());
    REQUIRE(restarted.error.empty());
    REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id == 2);

    auto declaring_state = declaring();
    REQUIRE_FALSE(declaring_state.can_push_solution());
    declaring_state.supersede();
    auto const late_success = process(declaring_state, jd_peer::declaration,
        declare_mining_job_success{1, {9}});
    REQUIRE(late_success.error.empty());
    REQUIRE_FALSE(late_success.progress);
    REQUIRE_FALSE(declaring_state.pending());
    REQUIRE_FALSE(declaring_state.work());
    REQUIRE(declaring_state.start(mining_template(), channel()).error.empty());

    auto full = installing(true);
    REQUIRE(full.can_push_solution());
    REQUIRE(process(full, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}).accepted);
    REQUIRE(full.can_push_solution());
    full.supersede();
    REQUIRE(full.can_push_solution());
    REQUIRE(full.work());
    REQUIRE(full.work()->upstream_job_id == 123);

    auto coinbase_only = installing(false);
    REQUIRE_FALSE(coinbase_only.can_push_solution());
    REQUIRE(process(coinbase_only, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}).accepted);
    REQUIRE_FALSE(coinbase_only.can_push_solution());

    auto refused = declaring();
    require_failure(refused, process(refused, jd_peer::declaration,
        declare_mining_job_error{1, "unknown-pool-policy", {}}));
    REQUIRE(refused.has_template());
    REQUIRE(refused.template_value().previous_block_hash == mining_template().previous_block_hash);
    REQUIRE_FALSE(refused.work());
    REQUIRE_FALSE(refused.can_push_solution());
}

TEST_CASE("sv2 JD payout request carries the token, template, script head and tag names", "[sv2 jd]") {
    auto const tmpl = mining_template();
    auto const upstream = channel();
    jd_declaration state("account.worker", true);
    state.use_payout_outputs(true);
    auto const started = state.start(tmpl, upstream);
    REQUIRE(started.error.empty());
    auto const allocated = process(state, jd_peer::declaration, allocation());
    REQUIRE(allocated.error.empty());
    REQUIRE(allocated.mining.empty());
    REQUIRE_FALSE(state.work());
    auto const request = decode<request_payout_outputs>(allocated.declaration);
    REQUIRE(request.request_id == 1);
    REQUIRE(request.mining_job_token == data_chunk{1, 2, 3});
    REQUIRE(request.available_payout_value == tmpl.coinbase_value);
    REQUIRE(request.height == 101);
    REQUIRE(request.prev_hash == tmpl.previous_block_hash);
    REQUIRE(request.nbits == tmpl.bits);
    // The height push, then the generation (the request id) as one push.
    auto const height = infrastructure::machine::number::from_int(int64_t(tmpl.height));
    REQUIRE(height);
    auto expected_head = domain::machine::operation(height->data()).to_data();
    expected_head.insert(expected_head.end(), {0x04, 0x01, 0x00, 0x00, 0x00});
    REQUIRE(request.coinbase_script_head == expected_head);
    REQUIRE(request.coinbase_script_head == script_head(1));
    REQUIRE(request.coinbase_script_head.size() <= node::mining::max_coinbase_script_head);
    // No padding: the pool's tag and the extranonce follow the head.
    REQUIRE(request.operator_name.empty());
    REQUIRE(request.node_subversion == node::get_user_agent({}));
    REQUIRE(allocation().coinbase_tx_outputs.size() >= output_bytes(paid_outputs()).size());
}

TEST_CASE("sv2 JD payout script head stays within the extension's 23 bytes", "[sv2 jd]") {
    // The largest height the request's U32 field holds needs a five-byte script
    // number, so the head is at most 11 bytes whatever the generation.
    for (size_t const height : {size_t{0}, size_t{16}, size_t{17}, size_t{0x7fffffff},
            size_t{0x80000000}, size_t{0xffffffff}}) {
        for (uint32_t const generation : {0u, 0xffffffffu}) {
            CAPTURE(height, generation);
            auto const head = node::mining::payout_coinbase_script_head(height, generation);
            REQUIRE(head);
            REQUIRE(head->size() <= 11);
            REQUIRE(head->size() <= node::mining::max_coinbase_script_head);
            auto const job = to_little_endian(generation);
            REQUIRE(data_chunk(head->end() - 5, head->end())
                == data_chunk{0x04, job[0], job[1], job[2], job[3]});
        }
    }
    auto const largest = node::mining::payout_coinbase_script_head(0xffffffff, 0);
    REQUIRE(largest);
    REQUIRE(largest->size() == 11);
    // A height the request cannot carry builds no head, so no request is sent
    // (the payout refusals test sees "height" in that failure).
    REQUIRE_FALSE(node::mining::payout_coinbase_script_head(size_t{0xffffffff} + 1, 0));
}

TEST_CASE("sv2 JD exact payout outputs are the declared coinbase, in order", "[sv2 jd]") {
    auto const paid = paid_outputs();
    // The pool's answer, head and tag, not the head alone.
    auto const prefix = answered_prefix(1);
    REQUIRE(prefix.size() > script_head(1).size());
    for (bool const full : {false, true}) {
        CAPTURE(full);
        auto state = requesting(full);
        auto const success = payout_success(1, paid, true);
        auto const result = process(state, jd_peer::declaration, success);
        REQUIRE(result.error.empty());
        REQUIRE(result.progress);
        REQUIRE(state.work());
        REQUIRE(state.work()->fixed_script);
        REQUIRE(state.work()->coinbase_version == 2);
        REQUIRE(state.work()->coinbase_input_sequence == 0xfffffffeu);
        REQUIRE(state.work()->coinbase_locktime == 100);
        REQUIRE(state.work()->coinbase_prefix == prefix);
        REQUIRE(state.work()->outputs == paid);
        declare_mining_job declaration{};
        if (full) {
            REQUIRE(result.mining.empty());
            declaration = decode<declare_mining_job>(result.declaration);
            REQUIRE(declaration.request_id == 1);
            REQUIRE(declaration.mining_job_token == data_chunk{1, 2, 3});
            auto const tx = declared_coinbase(declaration.coinbase_tx_prefix,
                declaration.coinbase_tx_suffix);
            REQUIRE(tx.version() == 2);
            REQUIRE(tx.locktime() == 100);
            REQUIRE(tx.inputs().size() == 1);
            REQUIRE(tx.inputs().front().sequence() == 0xfffffffeu);
            REQUIRE(tx.outputs() == paid);
            auto const script = tx.inputs().front().script().bytes();
            auto const upstream = channel();
            REQUIRE(script.size() == prefix.size() + upstream.extranonce_prefix.size()
                + upstream.extranonce_size);
            REQUIRE(std::equal(prefix.begin(), prefix.end(), script.begin()));
            REQUIRE(std::equal(upstream.extranonce_prefix.begin(), upstream.extranonce_prefix.end(),
                script.begin() + std::ptrdiff_t(prefix.size())));
            auto const installed = process(state, jd_peer::declaration,
                declare_mining_job_success{1, {9, 8}});
            REQUIRE(installed.error.empty());
            declaration = {};
            auto const custom = decode<set_custom_mining_job>(installed.mining);
            REQUIRE(custom.coinbase_tx_version == 2);
            REQUIRE(custom.coinbase_tx_input_sequence == 0xfffffffeu);
            REQUIRE(custom.coinbase_tx_locktime == 100);
            REQUIRE(custom.coinbase_prefix == prefix);
            REQUIRE(read_outputs(custom.coinbase_tx_outputs) == paid);
        } else {
            REQUIRE(result.declaration.empty());
            auto const custom = decode<set_custom_mining_job>(result.mining);
            REQUIRE(custom.request_id == 1);
            REQUIRE(custom.mining_job_token == data_chunk{1, 2, 3});
            REQUIRE(custom.coinbase_tx_version == 2);
            REQUIRE(custom.coinbase_tx_input_sequence == 0xfffffffeu);
            REQUIRE(custom.coinbase_tx_locktime == 100);
            REQUIRE(custom.coinbase_prefix == prefix);
            REQUIRE(read_outputs(custom.coinbase_tx_outputs) == paid);
            auto const tx = declared_coinbase(state.work()->coinbase_tx_prefix,
                state.work()->coinbase_tx_suffix);
            REQUIRE(tx.version() == 2);
            REQUIRE(tx.locktime() == 100);
            REQUIRE(tx.inputs().front().sequence() == 0xfffffffeu);
            REQUIRE(tx.outputs() == paid);
        }
    }
}

TEST_CASE("sv2 JD payout outputs without the exact flag keep every output", "[sv2 jd]") {
    auto const paid = paid_outputs(true);
    REQUIRE(paid.front().value() != mining_template().coinbase_value);
    auto state = requesting();
    auto const success = payout_success(1, paid, false);
    REQUIRE(success.flags == 0);
    REQUIRE(success.coinbase_tx_version == 0);
    REQUIRE(success.coinbase_tx_input_sequence == 0);
    REQUIRE(success.coinbase_tx_locktime == 0);
    auto const result = process(state, jd_peer::declaration, success);
    REQUIRE(result.error.empty());
    auto const declaration = decode<declare_mining_job>(result.declaration);
    auto const tx = declared_coinbase(declaration.coinbase_tx_prefix, declaration.coinbase_tx_suffix);
    REQUIRE(tx.version() == 1);
    REQUIRE(tx.locktime() == 0);
    REQUIRE(tx.inputs().front().sequence() == 0xffffffffu);
    REQUIRE(tx.outputs() == paid);
    REQUIRE(state.work()->coinbase_version == 1);
    REQUIRE(state.work()->coinbase_input_sequence == 0xffffffffu);
    REQUIRE(state.work()->coinbase_locktime == 0);
    REQUIRE(state.work()->fixed_script);
    uint64_t sum = 0;
    for (auto const& output : tx.outputs()) sum += output.value();
    REQUIRE(sum == mining_template().coinbase_value);
}

TEST_CASE("sv2 JD rejects a payout success that is not the reserved revenue", "[sv2 jd]") {
    auto nonzero = requesting();
    auto bad_fields = payout_success(1, paid_outputs(), false);
    bad_fields.coinbase_tx_version = 2;
    require_failure(nonzero, process(nonzero, jd_peer::declaration, bad_fields));
    REQUIRE(nonzero.has_template());

    auto flags = requesting();
    auto unknown = payout_success(1, paid_outputs(), true);
    unknown.flags = 2;
    auto const flagged = process(flags, jd_peer::declaration, unknown);
    require_failure(flags, flagged);
    REQUIRE(flagged.error.find("unknown flags") != std::string::npos);

    jd_declaration reserved("account.worker", true);
    reserved.use_payout_outputs(true);
    REQUIRE(reserved.start(mining_template(), channel()).error.empty());
    auto const reserved_request = process(reserved, jd_peer::declaration,
        allocate_mining_job_token_success{1, {1, 2, 3}, data_chunk{0}});
    REQUIRE(reserved_request.error.empty());
    REQUIRE(decode<request_payout_outputs>(reserved_request.declaration).request_id == 1);
    auto const overflow = process(reserved, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    require_failure(reserved, overflow);
    REQUIRE(overflow.error.find("reservation") != std::string::npos);

    auto mismatch = requesting();
    auto wrong = outputs();
    wrong.front().set_value(1);
    wrong.back().set_value(1);
    auto const unequal = process(mismatch, jd_peer::declaration, payout_success(1, wrong, true));
    require_failure(mismatch, unequal);
    REQUIRE(unequal.error.find("invalid payout outputs") != std::string::npos);

    jd_declaration tokens("account.worker", true);
    tokens.use_payout_outputs(true);
    REQUIRE(tokens.start(mining_template(), channel()).error.empty());
    REQUIRE(process(tokens, jd_peer::declaration,
        allocate_mining_job_token_success{1, {1, 2, 3}, data_chunk(400, 0x11)}).error.empty());
    auto cashtoken = paid_outputs();
    cashtoken.front().set_token_data(domain::chain::make_fungible(null_hash, 7));
    REQUIRE(output_bytes(cashtoken).size() <= 400);
    auto const with_token = process(tokens, jd_peer::declaration, payout_success(1, cashtoken, true));
    require_failure(tokens, with_token);
    REQUIRE(with_token.error.find("invalid payout outputs") != std::string::npos);

    auto tall = mining_template();
    tall.height = static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1;
    jd_declaration height("account.worker", true);
    height.use_payout_outputs(true);
    REQUIRE(height.start(tall, channel()).error.empty());
    auto const unfit = process(height, jd_peer::declaration, allocation());
    require_failure(height, unfit);
    REQUIRE(unfit.error.find("height") != std::string::npos);

    refuse_incomplete(payout_success(1, paid_outputs(), true), jd_peer::declaration, [] { return requesting(); });
    refuse_incomplete(request_payout_outputs_error{1, "invalid-request"}, jd_peer::declaration, [] { return requesting(); });
    refuse_incomplete(payout_outputs_stale{}, jd_peer::declaration, [] { return requesting(); });
}

TEST_CASE("sv2 JD stale payout outputs allocate again after a notice and wait without one", "[sv2 jd]") {
    auto noticed = requesting();
    auto const notice = process(noticed, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(notice.error.empty());
    REQUIRE(notice.declaration.empty());
    REQUIRE(notice.mining.empty());
    REQUIRE(noticed.pending());
    auto const consumed = process(noticed, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(consumed.error.empty());
    REQUIRE(decode<allocate_mining_job_token>(consumed.declaration).request_id == 2);
    REQUIRE_FALSE(noticed.work());

    // A stale answer with no notice before it: the pool's node is on another
    // tip. The attempt ends with nothing sent and nothing failed, and the same
    // object declares again.
    auto raced = requesting();
    auto const first = process(raced, jd_peer::declaration,
        request_payout_outputs_error{1, std::string(error_stale_payout_outputs)});
    REQUIRE(first.error.empty());
    REQUIRE(first.deferred);
    REQUIRE(first.declaration.empty());
    REQUIRE(first.mining.empty());
    REQUIRE_FALSE(first.progress);
    REQUIRE_FALSE(first.accepted);
    REQUIRE_FALSE(raced.pending());
    REQUIRE(raced.has_template());
    REQUIRE_FALSE(raced.work());

    // A reply to the request that ended is ignored, whatever it says.
    auto const late = process(raced, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(late.error.empty());
    REQUIRE_FALSE(late.deferred);
    REQUIRE(late.declaration.empty());
    REQUIRE_FALSE(raced.pending());

    auto const again = raced.start(mining_template(), channel());
    REQUIRE(again.error.empty());
    REQUIRE_FALSE(again.deferred);
    REQUIRE(decode<allocate_mining_job_token>(again.declaration).request_id == 2);
    auto const second_request = process(raced, jd_peer::declaration, allocation(2));
    REQUIRE(decode<request_payout_outputs>(second_request.declaration).request_id == 2);

    // It can happen any number of times, one block after another, and never
    // becomes a refusal.
    for (uint32_t id = 2; id < 12; ++id) {
        CAPTURE(id);
        auto const stale = process(raced, jd_peer::declaration,
            request_payout_outputs_error{id, std::string(error_stale_payout_outputs)});
        REQUIRE(stale.error.empty());
        REQUIRE(stale.deferred);
        REQUIRE_FALSE(raced.pending());
        REQUIRE(decode<allocate_mining_job_token>(
            raced.start(mining_template(), channel()).declaration).request_id == id + 1);
        REQUIRE(decode<request_payout_outputs>(
            process(raced, jd_peer::declaration, allocation(id + 1)).declaration).request_id == id + 1);
    }
    auto const settled = process(raced, jd_peer::declaration, payout_success(12, paid_outputs(), true));
    REQUIRE(settled.error.empty());
    REQUIRE_FALSE(settled.deferred);
    REQUIRE(raced.pending());

    // A notice that arrives while the replacement token is being allocated
    // still makes that token the stale one: it is replaced, not waited on.
    auto reset = requesting();
    auto const while_requesting = process(reset, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(while_requesting.error.empty());
    auto const explained = process(reset, jd_peer::declaration,
        request_payout_outputs_error{1, std::string(error_stale_payout_outputs)});
    REQUIRE(explained.error.empty());
    REQUIRE_FALSE(explained.deferred);
    REQUIRE(decode<allocate_mining_job_token>(explained.declaration).request_id == 2);
    auto const while_allocating = process(reset, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(while_allocating.error.empty());
    REQUIRE(while_allocating.declaration.empty());
    auto const discarded = process(reset, jd_peer::declaration, allocation(2));
    REQUIRE(decode<allocate_mining_job_token>(discarded.declaration).request_id == 3);
    REQUIRE(decode<request_payout_outputs>(
        process(reset, jd_peer::declaration, allocation(3)).declaration).request_id == 3);
    // The token of request 3 was allocated after the last notice, so a stale
    // answer to it is the tip difference again.
    auto const unexplained = process(reset, jd_peer::declaration,
        request_payout_outputs_error{3, std::string(error_stale_payout_outputs)});
    REQUIRE(unexplained.error.empty());
    REQUIRE(unexplained.deferred);
    REQUIRE_FALSE(reset.pending());

    // A notice with nothing in flight. Under an installed job its outputs are
    // those of a token the pool has left, and after a declaration that ended
    // on a stale answer it is what that declaration waits for: both ask the
    // owner to declare again, and neither sends or fails anything.
    auto installed = requesting(false);
    auto const custom = process(installed, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(custom.error.empty());
    REQUIRE_FALSE(custom.mining.empty());
    REQUIRE(process(installed, jd_peer::mining, set_custom_mining_job_success{7, 1, 123}).accepted);
    auto const moved = process(installed, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(moved.error.empty());
    REQUIRE(moved.outdated);
    REQUIRE_FALSE(moved.deferred);
    REQUIRE(moved.declaration.empty());
    REQUIRE(moved.mining.empty());
    // The installed job is still the work until the owner starts the next one.
    REQUIRE(installed.work());
    REQUIRE(installed.work()->upstream_accepted);
    auto const renewed = installed.start(mining_template(), channel());
    REQUIRE(renewed.error.empty());
    REQUIRE(decode<allocate_mining_job_token>(renewed.declaration).request_id == 2);

    auto waiting = requesting();
    REQUIRE(process(waiting, jd_peer::declaration,
        request_payout_outputs_error{1, std::string(error_stale_payout_outputs)}).deferred);
    auto const woken = process(waiting, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(woken.error.empty());
    REQUIRE(woken.outdated);
    REQUIRE_FALSE(waiting.pending());

    // In flight, a notice only marks the token: the reply owed is consumed
    // first. Before any template there is nothing to declare again.
    auto flying = requesting();
    auto const marked = process(flying, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(marked.error.empty());
    REQUIRE_FALSE(marked.outdated);
    jd_declaration fresh("account.worker", true);
    fresh.use_payout_outputs(true);
    auto const early = process(fresh, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(early.error.empty());
    REQUIRE_FALSE(early.outdated);

    // A declared or custom job on a token the pool has left can be refused with
    // the same code. It ends the attempt the same way; any other code is still
    // a refusal.
    auto declared_late = requesting();
    REQUIRE(process(declared_late, jd_peer::declaration, payout_success(1, paid_outputs(), true)).error.empty());
    auto const stale_declaration = process(declared_late, jd_peer::declaration,
        declare_mining_job_error{1, std::string(error_stale_payout_outputs), {}});
    REQUIRE(stale_declaration.error.empty());
    REQUIRE(stale_declaration.deferred);
    REQUIRE_FALSE(declared_late.pending());

    auto installed_late = requesting(false);
    REQUIRE_FALSE(process(installed_late, jd_peer::declaration,
        payout_success(1, paid_outputs(), true)).mining.empty());
    auto const stale_custom = process(installed_late, jd_peer::mining,
        set_custom_mining_job_error{7, 1, std::string(error_stale_payout_outputs)});
    REQUIRE(stale_custom.error.empty());
    REQUIRE(stale_custom.deferred);
    REQUIRE_FALSE(installed_late.pending());

    // The pool's node on another block, or unable to check the job just now,
    // with or without the payout outputs extension: the attempt ends and the
    // owner declares again.
    for (auto const code : {error_stale_chain_tip, error_template_unavailable}) {
        CAPTURE(code);
        auto plain = installing(false);
        auto const answer = process(plain, jd_peer::mining,
            set_custom_mining_job_error{7, 1, std::string(code)});
        REQUIRE(answer.error.empty());
        REQUIRE(answer.deferred);
        REQUIRE_FALSE(plain.pending());
        REQUIRE(decode<allocate_mining_job_token>(
            plain.start(mining_template(), channel()).declaration).request_id == 2);

        auto declared = declaring();
        auto const refused = process(declared, jd_peer::declaration,
            declare_mining_job_error{1, std::string(code), {}});
        REQUIRE(refused.error.empty());
        REQUIRE(refused.deferred);
        REQUIRE_FALSE(declared.pending());
    }
    // The stale payout code means nothing to a declaration that did not ask
    // for payout outputs: there it is a refusal like any unknown code.
    auto unasked = installing(false);
    require_failure(unasked, process(unasked, jd_peer::mining,
        set_custom_mining_job_error{7, 1, std::string(error_stale_payout_outputs)}));

    auto refused_late = requesting(false);
    REQUIRE_FALSE(process(refused_late, jd_peer::declaration,
        payout_success(1, paid_outputs(), true)).mining.empty());
    auto const refused_custom = process(refused_late, jd_peer::mining,
        set_custom_mining_job_error{7, 1, "invalid-job-param-value-version"});
    require_failure(refused_late, refused_custom);
    REQUIRE_FALSE(refused_custom.deferred);

    jd_declaration capped("account.worker", true);
    capped.use_payout_outputs(true);
    REQUIRE(decode<allocate_mining_job_token>(
        capped.start(mining_template(), channel()).declaration).request_id == 1);
    for (uint32_t i = 0; i < 8; ++i) {
        CAPTURE(i);
        auto const stale = process(capped, jd_peer::declaration, payout_outputs_stale{});
        REQUIRE(stale.error.empty());
        REQUIRE(stale.declaration.empty());
        auto const retried = process(capped, jd_peer::declaration, allocation(i + 1));
        REQUIRE(retried.error.empty());
        REQUIRE(decode<allocate_mining_job_token>(retried.declaration).request_id == i + 2);
    }
    // The ninth stale notice in a row is not a failure either: the
    // declaration waits, keeps nothing pending, and starts again as new.
    REQUIRE(process(capped, jd_peer::declaration, payout_outputs_stale{}).error.empty());
    auto const unsettled = process(capped, jd_peer::declaration, allocation(9));
    REQUIRE(unsettled.error.empty());
    REQUIRE(unsettled.deferred);
    REQUIRE(unsettled.declaration.empty());
    REQUIRE_FALSE(capped.pending());
    REQUIRE(capped.has_template());
    auto const restarted = capped.start(mining_template(), channel());
    REQUIRE(restarted.error.empty());
    REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id == 10);
}

TEST_CASE("sv2 JD other payout refusals fall back and leave the base path alone", "[sv2 jd]") {
    for (char const* code : {"invalid-mining-job-token", "invalid-request",
            "payout-outputs-too-large", "payout-outputs-unavailable"}) {
        CAPTURE(code);
        auto state = requesting();
        auto const refused = process(state, jd_peer::declaration,
            request_payout_outputs_error{1, code});
        require_failure(state, refused);
        REQUIRE(refused.error.find(code) != std::string::npos);
        REQUIRE(state.has_template());
        REQUIRE_FALSE(state.work());
    }

    auto wrong = requesting();
    require_failure(wrong, process(wrong, jd_peer::declaration, payout_success(2, paid_outputs(), true)));
    auto mining = requesting();
    require_failure(mining, process(mining, jd_peer::mining, payout_success(1, paid_outputs(), true)));

    auto base = allocating();
    base.use_payout_outputs(true);
    auto const declared = process(base, jd_peer::declaration, allocation());
    REQUIRE(declared.error.empty());
    REQUIRE_FALSE(decode<declare_mining_job>(declared.declaration).mining_job_token.empty());
    REQUIRE(base.work());
    REQUIRE_FALSE(base.work()->fixed_script);
    REQUIRE(base.work()->outputs.front().value() == mining_template().coinbase_value);

    auto idle = allocating();
    auto const ignored = process(idle, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(ignored.error.empty());
    REQUIRE(ignored.declaration.empty());
    REQUIRE(idle.pending());
    REQUIRE_FALSE(idle.work());
}

TEST_CASE("sv2 JD ignores a superseded reply after the next declaration starts", "[sv2 jd]") {
    auto state = allocating();
    state.supersede();
    auto const restarted = state.start(mining_template(), channel());
    REQUIRE(restarted.error.empty());
    REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id == 2);
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());

    auto const late_token = process(state, jd_peer::declaration, allocation(1));
    REQUIRE(late_token.error.empty());
    REQUIRE(late_token.declaration.empty());
    REQUIRE(late_token.mining.empty());
    REQUIRE_FALSE(late_token.progress);
    REQUIRE_FALSE(late_token.accepted);
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());

    auto const current_token = process(state, jd_peer::declaration, allocation(2));
    REQUIRE(current_token.error.empty());
    REQUIRE(current_token.progress);
    REQUIRE(decode<declare_mining_job>(current_token.declaration).request_id == 2);
    REQUIRE(state.pending());
    REQUIRE(state.work());
    REQUIRE_FALSE(state.work()->upstream_accepted);
    auto const generation = state.work()->generation;

    // The old token can also arrive once this declaration is already declaring.
    auto const late_token_again = process(state, jd_peer::declaration, allocation(1));
    REQUIRE(late_token_again.error.empty());
    REQUIRE(late_token_again.declaration.empty());
    REQUIRE(late_token_again.mining.empty());
    REQUIRE_FALSE(late_token_again.progress);
    REQUIRE(state.pending());
    REQUIRE(state.work()->generation == generation);
    REQUIRE_FALSE(state.can_push_solution());

    auto const late_declare = process(state, jd_peer::declaration,
        declare_mining_job_success{1, {9, 8}});
    REQUIRE(late_declare.error.empty());
    REQUIRE(late_declare.declaration.empty());
    REQUIRE(late_declare.mining.empty());
    REQUIRE_FALSE(late_declare.progress);
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.can_push_solution());
    REQUIRE(state.work()->generation == generation);

    auto const late_error = process(state, jd_peer::declaration,
        declare_mining_job_error{1, "stale", {}});
    REQUIRE(late_error.error.empty());
    REQUIRE(late_error.declaration.empty());
    REQUIRE(state.pending());
    REQUIRE(state.work()->generation == generation);

    auto const late_missing = process(state, jd_peer::declaration,
        provide_missing_transactions{1, {0}});
    REQUIRE(late_missing.error.empty());
    REQUIRE(late_missing.declaration.empty());
    REQUIRE(late_missing.mining.empty());
    REQUIRE_FALSE(late_missing.progress);
    REQUIRE(state.pending());
    REQUIRE(state.work()->generation == generation);

    auto const late_custom = process(state, jd_peer::mining,
        set_custom_mining_job_success{7, 1, 123});
    REQUIRE(late_custom.error.empty());
    REQUIRE_FALSE(late_custom.accepted);
    REQUIRE(late_custom.mining.empty());
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work()->upstream_accepted);

    auto const installed = process(state, jd_peer::declaration,
        declare_mining_job_success{2, {9, 8}});
    REQUIRE(installed.error.empty());
    REQUIRE(installed.progress);
    REQUIRE_FALSE(installed.mining.empty());
    REQUIRE(state.can_push_solution());
    REQUIRE(state.work()->generation == generation);
    REQUIRE_FALSE(state.work()->upstream_accepted);
}

TEST_CASE("sv2 JD still rejects a request id that is neither current nor retired", "[sv2 jd]") {
    auto allocating_state = allocating();
    allocating_state.supersede();
    REQUIRE(allocating_state.start(mining_template(), channel()).error.empty());
    require_failure(allocating_state, process(allocating_state, jd_peer::declaration, allocation(99)));

    auto declaring_state = declaring();
    declaring_state.supersede();
    REQUIRE(declaring_state.start(mining_template(), channel()).error.empty());
    REQUIRE(process(declaring_state, jd_peer::declaration, allocation(2)).error.empty());
    require_failure(declaring_state, process(declaring_state, jd_peer::declaration,
        declare_mining_job_success{99, {9}}));
}

TEST_CASE("sv2 JD fails a reply for the request id dropped after eight retired ids", "[sv2 jd]") {
    // allocating() issues request id 1. Each supersede records that id, and
    // the following start() issues the next one. The record keeps eight ids,
    // so the ninth replacement forgets id 1. A reply for it is then a request
    // this declaration does not have in flight.
    SECTION("ninth replacement drops request id 1") {
        auto dropped = allocating();
        for (uint32_t replacement = 0; replacement < 9; ++replacement) {
            dropped.supersede();
            auto const restarted = dropped.start(mining_template(), channel());
            REQUIRE(restarted.error.empty());
            REQUIRE(restarted.progress);
            REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id
                == replacement + 2);
        }
        require_failure(dropped, process(dropped, jd_peer::declaration, allocation(1)));
    }

    // Eight replacements still remember request id 2. The reply is ignored
    // and the declaration now in flight stays allocating.
    SECTION("eight replacements still ignore request id 2") {
        auto kept = allocating();
        for (uint32_t replacement = 0; replacement < 8; ++replacement) {
            kept.supersede();
            auto const restarted = kept.start(mining_template(), channel());
            REQUIRE(restarted.error.empty());
            REQUIRE(restarted.progress);
            REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id
                == replacement + 2);
        }
        auto const late = process(kept, jd_peer::declaration, allocation(2));
        REQUIRE(late.error.empty());
        REQUIRE(late.declaration.empty());
        REQUIRE(late.mining.empty());
        REQUIRE_FALSE(late.progress);
        REQUIRE_FALSE(late.accepted);
        REQUIRE(kept.pending());
        REQUIRE_FALSE(kept.work());
        // The id still in flight is 9. The ignored reply must not have taken it.
        auto const current = process(kept, jd_peer::declaration, allocation(9));
        REQUIRE(current.error.empty());
        REQUIRE(current.progress);
        REQUIRE(decode<declare_mining_job>(current.declaration).request_id == 9);
        REQUIRE(kept.pending());
        REQUIRE(kept.work());
        REQUIRE_FALSE(kept.work()->upstream_accepted);
    }
}

TEST_CASE("sv2 JD full-template sends a missing-transaction response above 1 MiB and under the frame maximum", "[sv2 jd]") {
    auto tmpl = template_with_script(jd_message_max_payload);
    auto const raw = transaction_bytes(tmpl.selection.txs.front());
    constexpr size_t response_overhead = 4 + 2 + 3;
    REQUIRE(raw.size() > jd_message_max_payload);
    REQUIRE(response_overhead + raw.size() > jd_message_max_payload);
    REQUIRE(response_overhead + raw.size() <= jd_frame_max_payload);
    REQUIRE(raw.size() <= tmpl.size_limit);

    jd_declaration state("worker", true);
    auto const started = state.start(std::move(tmpl), channel());
    REQUIRE(started.error.empty());
    REQUIRE(started.progress);
    auto const declared = process(state, jd_peer::declaration, allocation());
    REQUIRE(declared.error.empty());
    REQUIRE(declared.progress);
    auto const job = decode<declare_mining_job>(declared.declaration);
    REQUIRE(job.request_id == 1);
    REQUIRE(job.wtxid_list.size() == 1);
    REQUIRE(job.serialized_size() <= jd_frame_max_payload);

    auto const missing = process(state, jd_peer::declaration, provide_missing_transactions{1, {0}});
    REQUIRE(missing.error.empty());
    REQUIRE(missing.mining.empty());
    REQUIRE_FALSE(missing.progress);
    REQUIRE(state.pending());
    REQUIRE(state.work());
    REQUIRE(missing.declaration.size() > message_header::size + jd_message_max_payload);
    auto const response = decode<provide_missing_transactions_success>(missing.declaration);
    REQUIRE(response.request_id == 1);
    REQUIRE(response.serialized_size() > jd_message_max_payload);
    REQUIRE(response.serialized_size() <= jd_frame_max_payload);
    REQUIRE(response.transaction_list == std::vector<data_chunk>{raw});

    auto const installed = process(state, jd_peer::declaration, declare_mining_job_success{1, {9}});
    REQUIRE(installed.error.empty());
    REQUIRE(installed.progress);
    REQUIRE(state.can_push_solution());
}

TEST_CASE("sv2 JD full-template declines a list above SEQ0_64K and a reply above the frame maximum", "[sv2 jd]") {
    auto too_many = mining_template();
    too_many.selection.txs.resize(65536, too_many.selection.txs.front());
    jd_declaration counted("worker", true);
    auto const counted_result = counted.start(std::move(too_many), channel());
    require_failure(counted, counted_result);
    REQUIRE(counted_result.error.find("SEQ0_64K limit of 65535") != std::string::npos);

    // Payload is the request id, the count, a B0_16M length, and the
    // transaction (9 bytes plus the transaction). A script of (U24 max - 8)
    // already makes that payload exceed one frame. The template still fits
    // its own consensus size limit, so the refusal happens when the reply is
    // built: the U24 frame is the protocol's ceiling, which ABLA can outgrow.
    auto tmpl = template_with_script(jd_frame_max_payload - 8);
    auto const raw = transaction_bytes(tmpl.selection.txs.front());
    constexpr size_t response_overhead = 4 + 2 + 3;
    REQUIRE(response_overhead + raw.size() > jd_frame_max_payload);
    REQUIRE(raw.size() <= tmpl.size_limit);

    jd_declaration state("worker", true);
    REQUIRE(state.start(std::move(tmpl), channel()).error.empty());
    auto const declared = process(state, jd_peer::declaration, allocation());
    REQUIRE(declared.error.empty());
    REQUIRE(declared.progress);
    auto const missing = process(state, jd_peer::declaration, provide_missing_transactions{1, {0}});
    require_failure(state, missing);
    REQUIRE(missing.error.find("ProvideMissingTransactions.Success exceeds the SV2 frame maximum")
        != std::string::npos);
    REQUIRE(state.has_template());
}

TEST_CASE("sv2 JD pages a full-template list above SEQ0_64K with BCH large templates", "[sv2 jd]") {
    // Two full pages and five ids in DeclareMiningJob itself.
    auto const tmpl = template_with_transactions(2 * b0_64k_max + 5);
    jd_declaration state("worker", true);
    state.use_large_templates(true);
    REQUIRE(state.start(tmpl, channel()).error.empty());
    auto const declared = process(state, jd_peer::declaration, allocation());
    REQUIRE(declared.error.empty());
    REQUIRE(declared.progress);
    auto const frames = split_frames(declared.declaration);
    REQUIRE(frames.size() == 3);
    auto const first = decode<declare_mining_job_transactions>(frames[0]);
    auto const second = decode<declare_mining_job_transactions>(frames[1]);
    auto const job = decode<declare_mining_job>(frames[2]);
    REQUIRE(first.request_id == 1);
    REQUIRE(second.request_id == 1);
    REQUIRE(job.request_id == 1);
    REQUIRE(first.txid_list.size() == b0_64k_max);
    REQUIRE(second.txid_list.size() == b0_64k_max);
    REQUIRE(job.wtxid_list.size() == 5);
    std::vector<hash_digest> declared_ids = first.txid_list;
    declared_ids.insert(declared_ids.end(), second.txid_list.begin(), second.txid_list.end());
    declared_ids.insert(declared_ids.end(), job.wtxid_list.begin(), job.wtxid_list.end());
    std::vector<hash_digest> template_ids;
    for (auto const& tx : tmpl.selection.txs) template_ids.push_back(tx->hash());
    REQUIRE(declared_ids == template_ids);

    // U32 positions index the whole list and are answered in request order.
    uint32_t const last = 2 * b0_64k_max + 4;
    auto const missing = process(state, jd_peer::declaration,
        provide_missing_transactions_positions{1, {last, 0x10000u, 0}});
    REQUIRE(missing.error.empty());
    REQUIRE_FALSE(missing.progress);
    REQUIRE(decode<provide_missing_transactions_success>(missing.declaration).transaction_list
        == std::vector<data_chunk>{transaction_bytes(tmpl.selection.txs[last]),
            transaction_bytes(tmpl.selection.txs[0x10000u]),
            transaction_bytes(tmpl.selection.txs[0])});
    // The JDS asks in batches: a later core request is answered too.
    auto const again = process(state, jd_peer::declaration, provide_missing_transactions{1, {1}});
    REQUIRE(again.error.empty());
    REQUIRE(decode<provide_missing_transactions_success>(again.declaration).transaction_list
        == std::vector<data_chunk>{transaction_bytes(tmpl.selection.txs[1])});
    auto const installed = process(state, jd_peer::declaration, declare_mining_job_success{1, {9}});
    REQUIRE(installed.error.empty());
    REQUIRE(installed.progress);
    REQUIRE(state.can_push_solution());

    // A position past the declared list stays terminal.
    jd_declaration bounded("worker", true);
    bounded.use_large_templates(true);
    REQUIRE(bounded.start(tmpl, channel()).error.empty());
    REQUIRE(process(bounded, jd_peer::declaration, allocation()).error.empty());
    require_failure(bounded, process(bounded, jd_peer::declaration,
        provide_missing_transactions_positions{1, {last + 1}}));
}

TEST_CASE("sv2 JD sends a standard DeclareMiningJob when the list fits SEQ0_64K", "[sv2 jd]") {
    auto const tmpl = template_with_transactions(b0_64k_max);
    jd_declaration state("worker", true);
    state.use_large_templates(true);
    REQUIRE(state.start(tmpl, channel()).error.empty());
    auto const declared = process(state, jd_peer::declaration, allocation());
    REQUIRE(declared.error.empty());
    auto const frames = split_frames(declared.declaration);
    REQUIRE(frames.size() == 1);
    REQUIRE(decode<declare_mining_job>(frames.front()).wtxid_list.size() == b0_64k_max);
}

TEST_CASE("sv2 JD splits a reply above one frame under BCH large templates", "[sv2 jd]") {
    // Seventeen transactions near BCH's 1,000,000-byte maximum: one reply
    // cannot carry them all in a U24 frame, but every one fits on its own.
    constexpr size_t count = 17;
    auto const tmpl = template_with_transactions(count, 999900);
    size_t total = 0;
    for (auto const& tx : tmpl.selection.txs) {
        auto const raw = transaction_bytes(tx).size();
        REQUIRE(raw <= 1000000);
        total += 3 + raw;
    }
    REQUIRE(4 + 2 + total > jd_frame_max_payload);
    REQUIRE(tmpl.selection.total_size <= tmpl.size_limit);
    std::vector<uint32_t> everything(count);
    for (uint32_t index = 0; index < count; ++index) everything[index] = index;

    jd_declaration state("worker", true);
    state.use_large_templates(true);
    REQUIRE(state.start(tmpl, channel()).error.empty());
    REQUIRE(process(state, jd_peer::declaration, allocation()).error.empty());
    auto const first = process(state, jd_peer::declaration,
        provide_missing_transactions_positions{1, everything});
    REQUIRE(first.error.empty());
    // A prefix renews the declaration deadline: the JDS has to ask again.
    REQUIRE(first.progress);
    auto const prefix = decode<provide_missing_transactions_success>(first.declaration);
    REQUIRE(prefix.serialized_size() <= jd_frame_max_payload);
    REQUIRE_FALSE(prefix.transaction_list.empty());
    REQUIRE(prefix.transaction_list.size() < count);
    for (size_t index = 0; index < prefix.transaction_list.size(); ++index) {
        REQUIRE(prefix.transaction_list[index] == transaction_bytes(tmpl.selection.txs[index]));
    }
    // The JDS asks again for the rest, and that reply completes the list.
    std::vector<uint32_t> const rest(everything.begin() + prefix.transaction_list.size(), everything.end());
    auto const second = process(state, jd_peer::declaration, provide_missing_transactions_positions{1, rest});
    REQUIRE(second.error.empty());
    REQUIRE_FALSE(second.progress);
    auto const remainder = decode<provide_missing_transactions_success>(second.declaration);
    REQUIRE(prefix.transaction_list.size() + remainder.transaction_list.size() == count);
    REQUIRE(remainder.transaction_list.back() == transaction_bytes(tmpl.selection.txs.back()));

    // Without the extension the same request cannot be answered in one frame.
    jd_declaration standard("worker", true);
    REQUIRE(standard.start(tmpl, channel()).error.empty());
    REQUIRE(process(standard, jd_peer::declaration, allocation()).error.empty());
    std::vector<uint16_t> core;
    for (auto const index : everything) core.push_back(static_cast<uint16_t>(index));
    auto const refused = process(standard, jd_peer::declaration, provide_missing_transactions{1, core});
    require_failure(standard, refused);
    REQUIRE(refused.error.find("exceeds the SV2 frame maximum") != std::string::npos);
}

TEST_CASE("sv2 JD keeps BCH large template frames inert until negotiated", "[sv2 jd]") {
    auto state = declaring();
    auto const ignored = process(state, jd_peer::declaration, provide_missing_transactions_positions{1, {0}});
    REQUIRE(ignored.error.empty());
    REQUIRE(ignored.declaration.empty());
    REQUIRE(state.pending());

    jd_declaration negotiated("worker", true);
    negotiated.use_large_templates(true);
    REQUIRE(negotiated.start(mining_template(), channel()).error.empty());
    // Before DeclareMiningJob there is nothing to supply.
    require_failure(negotiated, process(negotiated, jd_peer::declaration,
        provide_missing_transactions_positions{1, {0}}));

    jd_declaration direction("worker", true);
    direction.use_large_templates(true);
    REQUIRE(direction.start(mining_template(), channel()).error.empty());
    REQUIRE(process(direction, jd_peer::declaration, allocation()).error.empty());
    require_failure(direction, process(direction, jd_peer::mining,
        provide_missing_transactions_positions{1, {0}}));

    // A replaced declaration's request is ignored after the next start.
    jd_declaration replaced("worker", true);
    replaced.use_large_templates(true);
    REQUIRE(replaced.start(mining_template(), channel()).error.empty());
    REQUIRE(process(replaced, jd_peer::declaration, allocation()).error.empty());
    replaced.supersede();
    REQUIRE(replaced.start(mining_template(), channel()).error.empty());
    auto const late = process(replaced, jd_peer::declaration, provide_missing_transactions_positions{1, {0}});
    REQUIRE(late.error.empty());
    REQUIRE(late.declaration.empty());
    REQUIRE(replaced.pending());
}

TEST_CASE("sv2 JD refuses negotiated large template positions that are not the in-flight supply", "[sv2 jd]") {
    // 0x4C54 has to be set before start: use_large_templates is ignored once
    // the declaration is pending. allocation() then leaves it declaring, which
    // is the only state that supplies missing transactions.
    auto const negotiated_declaring = [] {
        jd_declaration state("worker", true);
        state.use_large_templates(true);
        auto const started = state.start(mining_template(), channel());
        REQUIRE(started.error.empty());
        // The token id is the one in flight. The positions frame for id 2 names another.
        REQUIRE(decode<allocate_mining_job_token>(started.declaration).request_id == 1);
        auto const allocated = process(state, jd_peer::declaration, allocation());
        REQUIRE(allocated.error.empty());
        REQUIRE(allocated.progress);
        REQUIRE_FALSE(allocated.declaration.empty());
        return state;
    };

    // start() issues request id 1. Id 2 was never issued, and supersede() was
    // not called, so that id is not retired. The frame fails the request check.
    auto wrong_id = negotiated_declaring();
    auto const mismatch = process(wrong_id, jd_peer::declaration,
        provide_missing_transactions_positions{2, {0}});
    require_failure(wrong_id, mismatch);
    REQUIRE(mismatch.error.find("invalid missing transaction request") != std::string::npos);

    // The id is the one in flight. refuse_incomplete sends every proper prefix
    // and then one trailing byte, each on a new negotiated declaring state.
    // A body that does not parse fails the request.
    refuse_incomplete(provide_missing_transactions_positions{1, {0}},
        jd_peer::declaration, negotiated_declaring);

    // The channel bit shares the extension field with the id. The positions
    // message keeps 0x4C54 in the low 15 bits and sets the high bit. The body
    // names transaction 0 of the id in flight, so the flag is what makes the
    // frame the wrong direction.
    auto const positions = to_data_chunk(provide_missing_transactions_positions{1, {0}});
    auto channel_state = negotiated_declaring();
    auto const channel_frame = process(channel_state, jd_peer::declaration,
        static_cast<uint16_t>(large_templates_extension | message_header::channel_msg_flag),
        provide_missing_transactions_positions::message_type, positions);
    require_failure(channel_state, channel_frame);
    REQUIRE(channel_frame.error.find("unexpected large template message or direction")
        != std::string::npos);

    // 0x03 is not ProvideMissingTransactions.Positions. The body is a
    // positions payload for the id in flight, so the type is what makes the
    // frame unexpected.
    auto other_state = negotiated_declaring();
    auto const other_frame = process(other_state, jd_peer::declaration,
        large_templates_extension, 0x03, positions);
    require_failure(other_state, other_frame);
    REQUIRE(other_frame.error.find("unexpected large template message or direction")
        != std::string::npos);
}

TEST_CASE("sv2 JD exact payout outputs refuse a coinbase version outside 1..2", "[sv2 jd]") {
    for (uint32_t const version : {0u, 3u}) {
        CAPTURE(version);
        auto state = requesting();
        auto success = payout_success(1, paid_outputs(), true);
        success.coinbase_tx_version = version;
        auto const result = process(state, jd_peer::declaration, success);
        require_failure(state, result);
        REQUIRE(result.error.find("coinbase_tx_version") != std::string::npos);
        REQUIRE(state.has_template());
    }
}

TEST_CASE("sv2 JD exact payout outputs refuse a coinbase that is not final", "[sv2 jd]") {
    auto const height = static_cast<uint32_t>(mining_template().height);
    REQUIRE(height > 0);

    auto refused = requesting();
    auto not_final = payout_success(1, paid_outputs(), true);
    not_final.coinbase_tx_locktime = height;
    not_final.coinbase_tx_input_sequence = 0xfffffffeu;
    auto const result = process(refused, jd_peer::declaration, not_final);
    require_failure(refused, result);
    REQUIRE(result.error.find("coinbase_tx_locktime") != std::string::npos);
    REQUIRE(result.error.find("not final") != std::string::npos);
    REQUIRE(refused.has_template());

    auto finalized = requesting();
    auto max_sequence = payout_success(1, paid_outputs(), true);
    max_sequence.coinbase_tx_locktime = height;
    max_sequence.coinbase_tx_input_sequence = 0xffffffffu;
    auto const accepted = process(finalized, jd_peer::declaration, max_sequence);
    REQUIRE(accepted.error.empty());
    REQUIRE(accepted.progress);
    auto const job = decode<declare_mining_job>(accepted.declaration);
    auto const tx = declared_coinbase(job.coinbase_tx_prefix, job.coinbase_tx_suffix);
    REQUIRE(tx.version() == 2);
    REQUIRE(tx.locktime() == height);
    REQUIRE(tx.inputs().size() == 1);
    REQUIRE(tx.inputs().front().sequence() == 0xffffffffu);
    REQUIRE(finalized.work());
    REQUIRE(finalized.work()->coinbase_locktime == height);
    REQUIRE(finalized.work()->coinbase_input_sequence == 0xffffffffu);

    // height - 1 is the lock time the pool sends (below the block height).
    auto below = requesting();
    auto earlier = payout_success(1, paid_outputs(), true);
    earlier.coinbase_tx_locktime = height - 1;
    earlier.coinbase_tx_input_sequence = 0xfffffffeu;
    auto const pool = process(below, jd_peer::declaration, earlier);
    REQUIRE(pool.error.empty());
    REQUIRE(pool.progress);
    auto const declared = decode<declare_mining_job>(pool.declaration);
    auto const coinbase = declared_coinbase(declared.coinbase_tx_prefix, declared.coinbase_tx_suffix);
    REQUIRE(coinbase.locktime() == height - 1);
    REQUIRE(coinbase.inputs().front().sequence() == 0xfffffffeu);
    REQUIRE(below.work()->coinbase_locktime == height - 1);
    REQUIRE(below.work()->coinbase_input_sequence == 0xfffffffeu);
}

TEST_CASE("sv2 JD supplies missing transactions after a stale notice, then allocates again", "[sv2 jd]") {
    auto state = requesting();
    auto const declared = process(state, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(declared.error.empty());
    REQUIRE(decode<declare_mining_job>(declared.declaration).request_id == 1);
    REQUIRE(state.pending());

    auto const notice = process(state, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(notice.error.empty());
    REQUIRE(notice.declaration.empty());
    REQUIRE(notice.mining.empty());
    REQUIRE(state.pending());

    auto const expected = std::vector<data_chunk>{
        transaction_bytes(state.template_value().selection.txs[2]),
        transaction_bytes(state.template_value().selection.txs[0])};
    auto const missing = process(state, jd_peer::declaration, provide_missing_transactions{1, {2, 0}});
    REQUIRE(missing.error.empty());
    REQUIRE(missing.mining.empty());
    REQUIRE_FALSE(missing.progress);
    auto const response = decode<provide_missing_transactions_success>(missing.declaration);
    REQUIRE(response.request_id == 1);
    REQUIRE(response.transaction_list == expected);

    auto const success = process(state, jd_peer::declaration, declare_mining_job_success{1, {9, 8}});
    REQUIRE(success.error.empty());
    REQUIRE(success.progress);
    REQUIRE(success.mining.empty());
    REQUIRE_FALSE(success.accepted);
    auto const again = decode<allocate_mining_job_token>(success.declaration);
    REQUIRE(again.request_id == 2);
    REQUIRE(again.user_identifier == "account.worker");
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
}

TEST_CASE("sv2 JD payout coinbase that does not fit the template size limit is refused", "[sv2 jd]") {
    // The transactions fill the limit, so start() still allocates. The coinbase
    // is built only from the payout success, and that is what crosses the limit.
    auto small = mining_template();
    small.size_limit = small.selection.total_size;
    jd_declaration state("worker", true);
    state.use_payout_outputs(true);
    REQUIRE(state.start(small, channel()).error.empty());
    auto const requested = process(state, jd_peer::declaration, allocation());
    REQUIRE(requested.error.empty());
    REQUIRE(decode<request_payout_outputs>(requested.declaration).request_id == 1);
    auto const result = process(state, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    require_failure(state, result);
    REQUIRE(result.error.find("payout coinbase or template exceeds mining limits") != std::string::npos);
    REQUIRE(state.has_template());
}

TEST_CASE("sv2 JD payout coinbase prefix that does not start with the sent head is refused", "[sv2 jd]") {
    // The prefix is declared exactly, so the head this node sent must lead it:
    // the BIP34 height and the generation of this declaration.
    auto const head = script_head(1);
    std::vector<std::pair<char const*, data_chunk>> cases{
        {"empty", {}},
        {"head cut short", data_chunk(head.begin(), head.end() - 1)},
        {"another generation", answered_prefix(2)},
        {"tag before the head", [&] {
            auto prefix = answered_prefix(1);
            std::rotate(prefix.begin(), prefix.begin() + std::ptrdiff_t(head.size()), prefix.end());
            return prefix;
        }()},
    };
    auto other_height = answered_prefix(1);
    other_height[1] = 0x66;
    cases.emplace_back("another height", std::move(other_height));
    for (auto const& entry : cases) {
        CAPTURE(entry.first);
        auto state = requesting();
        auto success = payout_success(1, paid_outputs(), true);
        success.coinbase_prefix = entry.second;
        auto const result = process(state, jd_peer::declaration, success);
        require_failure(state, result);
        REQUIRE(result.error.find("does not start with the coinbase script head") != std::string::npos);
        REQUIRE(state.has_template());
    }

    // The head alone starts with itself and passes this check; what the pool
    // writes after it is the pool's.
    auto state = requesting();
    auto bare = payout_success(1, paid_outputs(), true);
    bare.coinbase_prefix = head;
    auto const accepted = process(state, jd_peer::declaration, bare);
    REQUIRE(accepted.error.empty());
    REQUIRE(state.work());
    REQUIRE(state.work()->coinbase_prefix == head);
}

TEST_CASE("sv2 JD payout coinbase with a scriptSig past 100 bytes is refused", "[sv2 jd]") {
    // A prefix that fills the scriptSig to exactly 100 bytes with the
    // channel's extranonce is declared; one byte more does not fit.
    auto const upstream = channel();
    auto const extranonce = upstream.extranonce_prefix.size() + size_t{upstream.extranonce_size};
    for (size_t const extra : {size_t{0}, size_t{1}}) {
        CAPTURE(extra);
        auto prefix = script_head(1);
        auto const rest = node::mining::coinbase_script_limit - extranonce - prefix.size() + extra;
        prefix.insert(prefix.end(), rest, uint8_t{'t'});
        auto state = requesting();
        auto success = payout_success(1, paid_outputs(), true);
        success.coinbase_prefix = prefix;
        auto const result = process(state, jd_peer::declaration, success);
        if (extra == 0) {
            REQUIRE(result.error.empty());
            REQUIRE(state.work());
            REQUIRE(state.work()->coinbase_prefix.size() + extranonce == node::mining::coinbase_script_limit);
        } else {
            require_failure(state, result);
            REQUIRE(result.error.find("payout coinbase or template exceeds mining limits") != std::string::npos);
        }
    }
}

TEST_CASE("sv2 JD payout success while not requesting is an unexpected response", "[sv2 jd]") {
    // A payout frame is applied only to the request that is in flight. Idle,
    // with the extension on and no start(), has no such request.
    jd_declaration idle("account.worker", true);
    idle.use_payout_outputs(true);
    auto const result = process(idle, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    require_failure(idle, result);
    REQUIRE(result.error.find("unexpected payout response") != std::string::npos);
}

TEST_CASE("sv2 JD stale notice then a payout error allocates again", "[sv2 jd]") {
    // The notice marks the request already sent. invalid-request is not itself
    // a reason to retry, so the next allocation is that mark being consumed.
    auto state = requesting();
    auto const notice = process(state, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(notice.error.empty());
    REQUIRE(notice.declaration.empty());
    REQUIRE(notice.mining.empty());
    REQUIRE(state.pending());
    auto const retried = process(state, jd_peer::declaration,
        request_payout_outputs_error{1, "invalid-request"});
    REQUIRE(retried.error.empty());
    REQUIRE(retried.progress);
    REQUIRE(retried.mining.empty());
    REQUIRE_FALSE(retried.accepted);
    auto const again = decode<allocate_mining_job_token>(retried.declaration);
    REQUIRE(again.request_id == 2);
    REQUIRE(again.user_identifier == "account.worker");
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
}

TEST_CASE("sv2 JD unknown payout message while requesting is refused", "[sv2 jd]") {
    // Success, error, and stale are the payout replies. Another type on this
    // extension is not one of them. The payload is empty, so the refusal is
    // the type, not a short body.
    auto state = requesting();
    REQUIRE(requested_payout_outputs_extension == 0x5052);
    auto const result = process(state, jd_peer::declaration,
        requested_payout_outputs_extension, 0x7f, data_chunk{});
    require_failure(state, result);
    REQUIRE(result.error.find("unexpected payout message") != std::string::npos);
}

TEST_CASE("sv2 JD stale notice after DeclareMiningJob then an error allocates again", "[sv2 jd]") {
    // DeclareMiningJob is already sent. The notice does not open a second
    // request; the error that answers this id does.
    auto state = requesting();
    auto const declared = process(state, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(declared.error.empty());
    REQUIRE(decode<declare_mining_job>(declared.declaration).request_id == 1);
    REQUIRE(state.pending());
    auto const notice = process(state, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(notice.error.empty());
    REQUIRE(notice.declaration.empty());
    REQUIRE(notice.mining.empty());
    REQUIRE(state.pending());
    auto const retried = process(state, jd_peer::declaration,
        declare_mining_job_error{1, "unknown-pool-policy", {}});
    REQUIRE(retried.error.empty());
    REQUIRE(retried.progress);
    REQUIRE(retried.mining.empty());
    REQUIRE_FALSE(retried.accepted);
    auto const again = decode<allocate_mining_job_token>(retried.declaration);
    REQUIRE(again.request_id == 2);
    REQUIRE(again.user_identifier == "account.worker");
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
}

TEST_CASE("sv2 JD stale notice after DeclareMiningJob.Success allocates again for either custom job reply", "[sv2 jd]") {
    // Success has sent SetCustomMiningJob and is waiting on the pool. The
    // notice leaves that reply in place. Either answer allocates the next token.
    auto state = requesting();
    auto const declared = process(state, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(declared.error.empty());
    REQUIRE(decode<declare_mining_job>(declared.declaration).request_id == 1);
    auto const installed = process(state, jd_peer::declaration, declare_mining_job_success{1, {9, 8}});
    REQUIRE(installed.error.empty());
    REQUIRE(installed.progress);
    REQUIRE(installed.declaration.empty());
    auto const custom = decode<set_custom_mining_job>(installed.mining);
    REQUIRE(custom.channel_id == channel().channel_id);
    REQUIRE(custom.request_id == 1);
    auto const notice = process(state, jd_peer::declaration, payout_outputs_stale{});
    REQUIRE(notice.error.empty());
    REQUIRE(notice.declaration.empty());
    REQUIRE(notice.mining.empty());
    REQUIRE(state.pending());
    REQUIRE(state.can_push_solution());
    REQUIRE(state.work());

    auto const expect_next_allocation = [&](jd_declaration::result const& retried) {
        REQUIRE(retried.error.empty());
        REQUIRE(retried.progress);
        REQUIRE(retried.mining.empty());
        REQUIRE_FALSE(retried.accepted);
        auto const again = decode<allocate_mining_job_token>(retried.declaration);
        REQUIRE(again.request_id == 2);
        REQUIRE(again.user_identifier == "account.worker");
        REQUIRE(state.pending());
        REQUIRE_FALSE(state.can_push_solution());
        REQUIRE_FALSE(state.work());
    };
    SECTION("set custom mining job error") {
        expect_next_allocation(process(state, jd_peer::mining,
            set_custom_mining_job_error{custom.channel_id, custom.request_id, "policy-refused"}));
    }
    SECTION("set custom mining job success") {
        expect_next_allocation(process(state, jd_peer::mining,
            set_custom_mining_job_success{custom.channel_id, custom.request_id, 123}));
    }
}

TEST_CASE("sv2 JD rebuilds pool outputs sent as 0x0A chunks and refuses them past the coinbase bound", "[sv2 jd]") {
    // Outputs past one B0_64K field arrive as 0x0A chunks and a core tail.
    // 29,408 P2PKH outputs of 34 bytes, then a last output whose script
    // brings the whole coinbase to max_tx_size, or one byte past it.
    auto const allocate = [](size_t last_script_bytes) {
        // 0x4C54 has to be set before start: it is ignored once pending.
        jd_declaration state("account.worker", true);
        state.use_large_templates(true);
        REQUIRE(state.start(mining_template(), channel()).error.empty());
        domain::chain::output::list paid(29408, outputs().front());
        REQUIRE(paid.front().serialized_size(true) == 34);
        // Its script length varint stays one byte.
        REQUIRE(last_script_bytes < 253);
        paid.push_back({0, domain::chain::script(data_chunk(last_script_bytes, 0x6a), false),
            std::nullopt});
        auto const bytes = output_bytes(paid);
        REQUIRE(bytes.size() > b0_64k_max);
        allocate_mining_job_token_coinbase_outputs chunk;
        chunk.request_id = 1;
        chunk.chunk.assign(bytes.begin(), bytes.end() - 100);
        auto const appended = process(state, jd_peer::declaration, chunk);
        REQUIRE(appended.error.empty());
        auto response = allocation();
        response.coinbase_tx_outputs.assign(bytes.end() - 100, bytes.end());
        auto result = process(state, jd_peer::declaration, response);
        return std::pair{std::move(state), std::move(result)};
    };
    auto const coinbase_size = [](jd_declaration const& state) {
        REQUIRE(state.work());
        return state.work()->coinbase_tx_prefix.size() + channel().extranonce_prefix.size()
            + channel().extranonce_size + state.work()->coinbase_tx_suffix.size();
    };

    auto [probe, probed] = allocate(17);
    REQUIRE(probed.error.empty());
    auto const size = coinbase_size(probe);
    REQUIRE(size < max_tx_size);
    auto const full_script = 17 + (max_tx_size - size);

    // A coinbase of exactly max_tx_size: rebuilt, then declared with 0x05 chunks.
    auto [kept, declared] = allocate(full_script);
    REQUIRE(declared.error.empty());
    REQUIRE(kept.pending());
    REQUIRE(coinbase_size(kept) == max_tx_size);
    byte_reader frames(declared.declaration);
    auto const first = message_header::from_data(frames);
    REQUIRE(first);
    REQUIRE(first->extension_type == large_templates_extension);
    REQUIRE(first->msg_type == declare_mining_job_coinbase_suffix::message_type);

    // One byte past it.
    auto [refused, result] = allocate(full_script + 1);
    require_failure(refused, result);
}

TEST_CASE("sv2 JD holds coinbase chunks to 17 pieces and the 1,000,000-byte coinbase", "[sv2 jd]") {
    // CHIP-2026-12 0x4C54 chunking rules 5 and 6: at most
    // max(16, ceil(max_coinbase_tx_size / 65535) + 1) = 17 chunks, and no more
    // bytes than one coinbase may hold, checked before the bytes are kept.
    auto const large = [](bool payout) {
        jd_declaration state("account.worker", true);
        state.use_payout_outputs(payout);
        state.use_large_templates(true);
        REQUIRE(state.start(mining_template(), channel()).error.empty());
        if (payout) {
            auto const allocated = process(state, jd_peer::declaration, allocation());
            REQUIRE(allocated.error.empty());
            REQUIRE(decode<request_payout_outputs>(allocated.declaration).request_id == 1);
        }
        return state;
    };
    auto const piece = [](bool payout, size_t size) {
        data_chunk bytes(size, 0x51);
        if (payout) return std::pair{payout_outputs_chunk::message_type,
            to_data_chunk(payout_outputs_chunk{1, std::move(bytes)})};
        return std::pair{allocate_mining_job_token_coinbase_outputs::message_type,
            to_data_chunk(allocate_mining_job_token_coinbase_outputs{1, std::move(bytes)})};
    };
    auto const send = [&](jd_declaration& state, bool payout, size_t size) {
        auto const [type, payload] = piece(payout, size);
        auto const extension_type = payout ? requested_payout_outputs_extension : large_templates_extension;
        return process(state, jd_peer::declaration, extension_type, type, payload);
    };
    for (bool const payout : {false, true}) {
        CAPTURE(payout);
        auto const too_large = payout ? "payout outputs exceed the consensus coinbase size"
            : "coinbase outputs exceed the consensus coinbase size";
        SECTION("seventeen chunks are kept, an eighteenth closes") {
            auto state = large(payout);
            for (size_t index = 0; index < 17; ++index) {
                CAPTURE(index);
                REQUIRE(send(state, payout, 1).error.empty());
            }
            auto const result = send(state, payout, 1);
            REQUIRE(result.error == "too many coinbase chunks");
            require_failure(state, result);
        }
        SECTION("chunks may fill the coinbase, one byte more closes") {
            auto state = large(payout);
            REQUIRE(send(state, payout, max_coinbase_tx_size - 1).error.empty());
            REQUIRE(send(state, payout, 1).error.empty());
            auto const result = send(state, payout, 1);
            REQUIRE(result.error == "coinbase chunks exceed the consensus coinbase size");
            require_failure(state, result);
        }
        SECTION("one chunk above the coinbase closes") {
            auto state = large(payout);
            auto const result = send(state, payout, max_coinbase_tx_size + 1);
            REQUIRE(result.error == "coinbase chunks exceed the consensus coinbase size");
            require_failure(state, result);
        }
        SECTION("the ending message's tail counts toward the coinbase") {
            for (size_t const tail : {size_t{10}, size_t{11}}) {
                CAPTURE(tail);
                auto state = large(payout);
                REQUIRE(send(state, payout, max_coinbase_tx_size - 10).error.empty());
                jd_declaration::result result;
                if (payout) {
                    auto success = payout_success(1, paid_outputs(), false);
                    success.coinbase_tx_outputs.assign(tail, 0x51);
                    result = process(state, jd_peer::declaration, success);
                } else {
                    auto response = allocation();
                    response.coinbase_tx_outputs.assign(tail, 0x51);
                    result = process(state, jd_peer::declaration, response);
                }
                // At the bound the bytes pass the size check and fail later
                // on what they hold; one byte more is refused for its size.
                auto const later = payout ? "payout outputs exceed the token reservation"
                    : "invalid pool coinbase outputs";
                REQUIRE(result.error == (tail == 10 ? later : too_large));
                require_failure(state, result);
            }
        }
    }
}

namespace {

// A payout declaration whose outputs wait for the verify node. Its
// VerifyPayoutOutputs is checked here field by field against the request.
jd_declaration verifying(bool full = true, bool verify_large = false, bool jds_large = false) {
    jd_declaration state("account.worker", full);
    state.use_payout_outputs(true);
    state.use_verification(true);
    state.use_verify_large_templates(verify_large);
    state.use_large_templates(jds_large);
    REQUIRE(state.start(mining_template(), channel()).error.empty());
    auto const allocated = process(state, jd_peer::declaration, allocation());
    REQUIRE(allocated.error.empty());
    REQUIRE(allocated.verify.empty());
    auto const request = decode<request_payout_outputs>(allocated.declaration);
    auto const answered = process(state, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(answered.error.empty());
    REQUIRE(answered.progress);
    REQUIRE(answered.declaration.empty());
    REQUIRE(answered.mining.empty());
    REQUIRE_FALSE(answered.deferred);
    auto const verify = decode<verify_payout_outputs>(answered.verify);
    REQUIRE(verify.request_id == request.request_id);
    REQUIRE(verify.mining_job_token == request.mining_job_token);
    REQUIRE(verify.user_identifier == "account.worker");
    REQUIRE(verify.available_payout_value == request.available_payout_value);
    REQUIRE(verify.height == request.height);
    REQUIRE(verify.prev_hash == request.prev_hash);
    REQUIRE(verify.nbits == request.nbits);
    REQUIRE(verify.coinbase_script_head == request.coinbase_script_head);
    REQUIRE(verify.operator_name == request.operator_name);
    REQUIRE(verify.node_subversion == request.node_subversion);
    // Nothing reaches the pool or downstream miners before the answer.
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
    REQUIRE_FALSE(state.can_push_solution());
    return state;
}

// The answer of the verify node, equal to the pool answer of verifying().
verify_payout_outputs_success verified(uint32_t id = 1) {
    auto const pool = payout_success(id, paid_outputs(), true);
    return {pool.request_id, pool.flags, pool.coinbase_tx_version,
        pool.coinbase_tx_input_sequence, pool.coinbase_tx_locktime,
        pool.coinbase_tx_outputs, pool.coinbase_prefix};
}

} // namespace

TEST_CASE("sv2 JD declares payout outputs only after the verify node computes the same", "[sv2 jd]") {
    for (bool const full : {false, true}) {
        CAPTURE(full);
        auto state = verifying(full);
        auto const result = process(state, jd_peer::verify, verified());
        REQUIRE(result.error.empty());
        REQUIRE(result.progress);
        REQUIRE(result.verify.empty());
        REQUIRE(state.work());
        REQUIRE(state.work()->outputs == paid_outputs());
        REQUIRE(state.work()->coinbase_prefix == answered_prefix(1));
        REQUIRE(state.work()->coinbase_version == 2);
        REQUIRE(state.work()->upstream_channel_id == channel().channel_id);
        if (full) {
            REQUIRE(result.mining.empty());
            auto const declaration = decode<declare_mining_job>(result.declaration);
            REQUIRE(declaration.request_id == 1);
            REQUIRE(declaration.mining_job_token == data_chunk{1, 2, 3});
            REQUIRE(declared_coinbase(declaration.coinbase_tx_prefix,
                declaration.coinbase_tx_suffix).outputs() == paid_outputs());
        } else {
            REQUIRE(result.declaration.empty());
            auto const custom = decode<set_custom_mining_job>(result.mining);
            REQUIRE(custom.request_id == 1);
            REQUIRE(custom.mining_job_token == data_chunk{1, 2, 3});
            REQUIRE(read_outputs(custom.coinbase_tx_outputs) == paid_outputs());
        }
    }

    // Off by default, and a switch while a declaration is in flight waits for
    // the next one: this payout answer is declared at once.
    auto direct = requesting();
    direct.use_verification(true);
    auto const declared = process(direct, jd_peer::declaration, payout_success(1, paid_outputs(), true));
    REQUIRE(declared.error.empty());
    REQUIRE(declared.verify.empty());
    REQUIRE(decode<declare_mining_job>(declared.declaration).request_id == 1);
}

TEST_CASE("sv2 JD falls back when the verify node computes other payout outputs", "[sv2 jd]") {
    std::vector<verify_payout_outputs_success> differing(6, verified());
    differing[0].flags = 0;
    differing[1].coinbase_tx_version = 1;
    differing[2].coinbase_tx_input_sequence = 0xffffffffu;
    differing[3].coinbase_tx_locktime = 99;
    differing[4].coinbase_tx_outputs.back() = 0x53;
    differing[5].coinbase_prefix.pop_back();
    for (size_t i = 0; i < differing.size(); ++i) {
        CAPTURE(i);
        auto state = verifying();
        auto const refused = process(state, jd_peer::verify, differing[i]);
        require_failure(state, refused);
        REQUIRE(refused.error == "the verify node computed other payout outputs than the pool");
        REQUIRE(state.has_template());
    }
}

TEST_CASE("sv2 JD waits on verify errors that pass by themselves and falls back on the rest", "[sv2 jd]") {
    for (auto const code : {error_verify_rate_limited, error_unknown_anchor, error_stale_payout_outputs}) {
        CAPTURE(code);
        auto state = verifying();
        auto const waited = process(state, jd_peer::verify,
            verify_payout_outputs_error{1, std::string(code)});
        REQUIRE(waited.error.empty());
        REQUIRE(waited.deferred);
        REQUIRE(waited.declaration.empty());
        REQUIRE(waited.mining.empty());
        REQUIRE(waited.verify.empty());
        REQUIRE_FALSE(state.pending());
        REQUIRE_FALSE(state.work());
        REQUIRE(state.has_template());
        // The attempt is over: a late answer to it changes nothing.
        auto const late = process(state, jd_peer::verify, verified());
        REQUIRE(late.error.empty());
        REQUIRE_FALSE(late.progress);
        // The next declaration asks for a new token.
        auto const again = state.start(mining_template(), channel());
        REQUIRE(decode<allocate_mining_job_token>(again.declaration).request_id == 2);
    }
    for (char const* code : {"invalid-mining-job-token", "invalid-request",
            "payout-outputs-too-large", "payout-outputs-unavailable", "verify-rate-limite"}) {
        CAPTURE(code);
        auto state = verifying();
        auto const refused = process(state, jd_peer::verify, verify_payout_outputs_error{1, code});
        require_failure(state, refused);
        REQUIRE(refused.error == std::string("payout outputs verification refused: ") + code);
    }
}

TEST_CASE("sv2 JD verify replies must match the request, the peer and the state", "[sv2 jd]") {
    auto wrong_id = verifying();
    require_failure(wrong_id, process(wrong_id, jd_peer::verify, verified(2)));
    auto wrong_error_id = verifying();
    require_failure(wrong_error_id, process(wrong_error_id, jd_peer::verify,
        verify_payout_outputs_error{2, std::string(error_unknown_anchor)}));

    // The pool does not answer for the verify node, nor the other way round.
    auto from_pool = verifying();
    require_failure(from_pool, process(from_pool, jd_peer::declaration, verified()));
    auto pool_answer = verifying();
    require_failure(pool_answer, process(pool_answer, jd_peer::verify,
        payout_success(1, paid_outputs(), true)));
    auto second_pool_answer = verifying();
    require_failure(second_pool_answer, process(second_pool_answer, jd_peer::declaration,
        payout_success(1, paid_outputs(), true)));
    auto notice = verifying();
    require_failure(notice, process(notice, jd_peer::verify, payout_outputs_stale{}));
    auto base = verifying();
    require_failure(base, process(base, jd_peer::verify, allocation()));
    auto channel_bit = verifying();
    auto const bytes = to_data_chunk(verified());
    require_failure(channel_bit, process(channel_bit, jd_peer::verify,
        uint16_t(requested_payout_outputs_extension | message_header::channel_msg_flag),
        verify_payout_outputs_success::message_type, bytes));

    // An answer before the pool answered is not owed yet.
    auto early = requesting();
    require_failure(early, process(early, jd_peer::verify, verified()));
    auto idle = allocating();
    require_failure(idle, process(idle, jd_peer::verify, verified()));

    refuse_incomplete(verified(), jd_peer::verify, [] { return verifying(); });
    refuse_incomplete(verify_payout_outputs_error{1, "unknown-anchor"}, jd_peer::verify,
        [] { return verifying(); });
}

TEST_CASE("sv2 JD stale notice while verifying allocates again after the verify reply", "[sv2 jd]") {
    for (bool const agreed : {true, false}) {
        CAPTURE(agreed);
        auto state = verifying();
        auto const noted = process(state, jd_peer::declaration, payout_outputs_stale{});
        REQUIRE(noted.error.empty());
        REQUIRE(noted.declaration.empty());
        REQUIRE(noted.verify.empty());
        REQUIRE(state.pending());
        // The reply owed is consumed, then a new token is asked for.
        auto const restarted = agreed
            ? process(state, jd_peer::verify, verified())
            : process(state, jd_peer::verify, verify_payout_outputs_error{1, "invalid-request"});
        REQUIRE(restarted.error.empty());
        REQUIRE(restarted.verify.empty());
        REQUIRE(restarted.mining.empty());
        REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id == 2);
        REQUIRE(state.pending());
        REQUIRE_FALSE(state.work());
    }
}

TEST_CASE("sv2 JD ignores a verify reply for a superseded declaration", "[sv2 jd]") {
    auto state = verifying();
    state.supersede();
    REQUIRE_FALSE(state.pending());
    auto const restarted = state.start(mining_template(), channel());
    REQUIRE(decode<allocate_mining_job_token>(restarted.declaration).request_id == 2);
    auto const late = process(state, jd_peer::verify, verified(1));
    REQUIRE(late.error.empty());
    REQUIRE_FALSE(late.progress);
    REQUIRE(late.declaration.empty());
    REQUIRE(state.pending());
    REQUIRE_FALSE(state.work());
    auto const late_error = process(state, jd_peer::verify,
        verify_payout_outputs_error{1, "invalid-request"});
    REQUIRE(late_error.error.empty());
    REQUIRE(state.pending());
}

TEST_CASE("sv2 JD takes a SetTarget sent while verifying for the declared job", "[sv2 jd]") {
    auto later = target();
    later.back() = 0x12;
    auto state = verifying();
    state.note_target(later);
    REQUIRE(process(state, jd_peer::verify, verified()).error.empty());
    REQUIRE(state.work());
    REQUIRE(state.work()->upstream_target == later);
}

TEST_CASE("sv2 JD rebuilds verify node outputs sent as 0x07 chunks within the CHIP bounds", "[sv2 jd]") {
    auto const send = [](jd_declaration& state, data_chunk bytes, uint32_t id = 1) {
        return process(state, jd_peer::verify, payout_outputs_chunk{id, std::move(bytes)});
    };
    data_chunk const all = verified().coinbase_tx_outputs;
    REQUIRE(all.size() > 2);

    SECTION("chunks then the tail rebuild the outputs of the pool") {
        auto state = verifying(true, true);
        REQUIRE(send(state, {all.begin(), all.begin() + 1}).error.empty());
        REQUIRE(send(state, {all.begin() + 1, all.end() - 1}).error.empty());
        auto tail = verified();
        tail.coinbase_tx_outputs.assign(all.end() - 1, all.end());
        auto const result = process(state, jd_peer::verify, tail);
        REQUIRE(result.error.empty());
        REQUIRE(state.work());
        REQUIRE(state.work()->outputs == paid_outputs());
        REQUIRE(decode<declare_mining_job>(result.declaration).request_id == 1);
    }
    SECTION("chunks may carry every byte and leave the tail empty") {
        auto state = verifying(true, true);
        REQUIRE(send(state, all).error.empty());
        auto tail = verified();
        tail.coinbase_tx_outputs.clear();
        auto const result = process(state, jd_peer::verify, tail);
        REQUIRE(result.error.empty());
        REQUIRE(decode<declare_mining_job>(result.declaration).request_id == 1);
    }
    SECTION("rebuilt outputs one byte off the pool fall back") {
        auto state = verifying(true, true);
        auto changed = all;
        changed.back() = 0x53;
        REQUIRE(send(state, {changed.begin(), changed.end() - 1}).error.empty());
        auto tail = verified();
        tail.coinbase_tx_outputs.assign(changed.end() - 1, changed.end());
        auto const result = process(state, jd_peer::verify, tail);
        REQUIRE(result.error == "the verify node computed other payout outputs than the pool");
        require_failure(state, result);
    }
    SECTION("without 0x4C54 from the verify node a chunk closes") {
        // The JDS grant does not count for the verify connection.
        auto state = verifying(true, false, true);
        auto const result = send(state, {0x01});
        REQUIRE(result.error == "payout verification chunk without 0x4C54");
        require_failure(state, result);
    }
    SECTION("an empty chunk or one for another request closes") {
        auto empty = verifying(true, true);
        // Request id 1, then an empty B0_16M: the writer refuses to build it.
        auto const none = process(empty, jd_peer::verify, requested_payout_outputs_extension,
            payout_outputs_chunk::message_type, data_chunk{1, 0, 0, 0, 0, 0, 0});
        REQUIRE(none.error == "invalid payout verification chunk");
        require_failure(empty, none);
        auto other = verifying(true, true);
        auto const result = send(other, {0x01}, 2);
        REQUIRE(result.error == "invalid payout verification chunk");
        require_failure(other, result);
    }
    SECTION("a chunk after the answer closes") {
        auto state = verifying(true, true);
        REQUIRE(process(state, jd_peer::verify, verified()).error.empty());
        auto const result = send(state, {0x01});
        REQUIRE(result.error == "unexpected payout verification response");
        require_failure(state, result);
    }
    SECTION("seventeen chunks are kept, an eighteenth closes") {
        auto state = verifying(true, true);
        for (size_t index = 0; index < coinbase_chunk_cap; ++index) {
            CAPTURE(index);
            REQUIRE(send(state, {0x51}).error.empty());
        }
        auto const result = send(state, {0x51});
        REQUIRE(result.error == "too many coinbase chunks");
        require_failure(state, result);
    }
    SECTION("chunks may fill the coinbase, one byte more closes") {
        auto state = verifying(true, true);
        REQUIRE(send(state, data_chunk(max_coinbase_tx_size - 1, 0x51)).error.empty());
        REQUIRE(send(state, {0x51}).error.empty());
        auto const result = send(state, {0x51});
        REQUIRE(result.error == "coinbase chunks exceed the consensus coinbase size");
        require_failure(state, result);
    }
    SECTION("the tail of the answer counts toward the coinbase") {
        for (size_t const tail_size : {size_t{10}, size_t{11}}) {
            CAPTURE(tail_size);
            auto state = verifying(true, true);
            REQUIRE(send(state, data_chunk(max_coinbase_tx_size - 10, 0x51)).error.empty());
            auto tail = verified();
            tail.coinbase_tx_outputs.assign(tail_size, 0x51);
            auto const result = process(state, jd_peer::verify, tail);
            // Within the bound the outputs are compared, and these differ.
            REQUIRE(result.error == (tail_size == 10
                ? "the verify node computed other payout outputs than the pool"
                : "verified payout outputs exceed the consensus coinbase size"));
            require_failure(state, result);
        }
    }
    SECTION("a frame above 1 MiB needs the grant of the verify node") {
        // Request id, B0_16M length, chunk: a payload of `size` bytes.
        auto const frame_of = [](size_t size) {
            return to_data_chunk(payout_outputs_chunk{1, data_chunk(size - 4 - 3, 0x51)});
        };
        REQUIRE(frame_of(jd_message_max_payload).size() == jd_message_max_payload);
        auto const chunk_type = payout_outputs_chunk::message_type;
        // Granted by the JDS only: 1 MiB is read, one byte more is not.
        auto at = verifying(true, false, true);
        auto const read = process(at, jd_peer::verify, requested_payout_outputs_extension,
            chunk_type, frame_of(jd_message_max_payload));
        REQUIRE(read.error == "payout verification chunk without 0x4C54");
        auto past = verifying(true, false, true);
        auto const refused = process(past, jd_peer::verify, requested_payout_outputs_extension,
            chunk_type, frame_of(jd_message_max_payload + 1));
        REQUIRE(refused.error == "invalid declaration frame length");
        require_failure(past, refused);
        // Granted by the verify node: the frame is read, and its chunk is
        // above the coinbase bound.
        auto granted = verifying(true, true);
        auto const above = process(granted, jd_peer::verify, requested_payout_outputs_extension,
            chunk_type, frame_of(jd_message_max_payload + 1));
        REQUIRE(above.error == "coinbase chunks exceed the consensus coinbase size");
        require_failure(granted, above);
    }
}
