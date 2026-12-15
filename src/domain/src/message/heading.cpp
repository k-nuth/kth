// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/domain/message/heading.hpp>

#include <kth/domain/constants.hpp>
#include <kth/domain/message/messages.hpp>
#include <kth/domain/message/version.hpp>
#include <kth/domain/multi_crypto_support.hpp>

#include <kth/infrastructure/message/message_tools.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>

namespace kth::domain::message {

size_t heading::maximum_size() {
    // This assumes that the heading doesn't shrink in size.
    return satoshi_fixed_size();
}

// Pre-Witness:
// A maximal inventory is 50,000 entries, the largest valid message.
// Inventory with 50,000 entries is 3 + 36 * 50,000 bytes (1,800,003).
// The variable integer portion is maximum 3 bytes (with a count of 50,000).
// According to protocol documentation get_blocks is limited only by the
// general maximum payload size of 0x02000000 (33,554,432). But this is an
// absurd limit for a message that is properly [10 + log2(height) + 1]. Since
// protocol limits height to 2^32 this is 43. Even with expansion to 2^62
// this is limited to 75. So limit payloads to the max inventory payload size.
// Post-Witness:
// The maximum block size inclusive of witness is greater than 1,800,003, so
// with witness-enabled block size (4,000,000).
size_t heading::maximum_payload_size(uint32_t /*unused*/, uint32_t magic, bool is_chipnet) {
    /*    static constexpr
    size_t vector = sizeof(uint32_t) + hash_size;
    static constexpr
    size_t maximum = 3u + vector * max_inventory;
    static_assert(maximum <= max_size_t, "maximum_payload_size overflow");
*/

    return get_max_payload_size(get_network(magic, is_chipnet));
}

size_t heading::maximum_payload_size(uint32_t /*unused*/, domain::config::network network) {
    return get_max_payload_size(network);
}

size_t heading::satoshi_fixed_size() {
    return sizeof(uint32_t) + command_size + sizeof(uint32_t) +
           sizeof(uint32_t);
}

heading::heading(uint32_t magic, std::string_view command, uint32_t payload_size, uint32_t checksum)
    : magic_(magic), command_(command), payload_size_(payload_size), checksum_(checksum) {
}

// Deserialization.
//-----------------------------------------------------------------------------

// static
expect<heading> heading::from_data(byte_reader& reader, uint32_t /*version*/) {
    auto const magic = reader.read_little_endian<uint32_t>();
    if ( ! magic) {
        return std::unexpected(magic.error());
    }
    auto const command = reader.read_string(command_size);
    if ( ! command) {
        return std::unexpected(command.error());
    }
    auto const payload_size = reader.read_little_endian<uint32_t>();
    if ( ! payload_size) {
        return std::unexpected(payload_size.error());
    }
    auto const checksum = reader.read_little_endian<uint32_t>();
    if ( ! checksum) {
        return std::unexpected(checksum.error());
    }
    return heading(*magic, *command, *payload_size, *checksum);
}

// Serialization.
//-----------------------------------------------------------------------------

data_chunk heading::to_data() const {
    return kth::to_data_chunk(*this);
}

expect<void> heading::to_data(byte_writer& writer) const noexcept {
    if (auto r = writer.write_little_endian<uint32_t>(magic_); ! r) return r;
    if (auto r = writer.write_string_fixed(command_, command_size); ! r) return r;
    if (auto r = writer.write_little_endian<uint32_t>(payload_size_); ! r) return r;
    return writer.write_little_endian<uint32_t>(checksum_);
}

message_type heading::type() const {
    // TODO(legacy): convert to static map.
    if (command_ == address::command) return message_type::address;
    if (command_ == alert::command) return message_type::alert;
    if (command_ == block_transactions::command) return message_type::block_transactions;
    if (command_ == block::command) return message_type::block;
    if (command_ == compact_block::command) return message_type::compact_block;
#if defined(KTH_WITH_NEUTRINO)
    if (command_ == compact_filter::command) return message_type::compact_filter;
    if (command_ == compact_filter_checkpoint::command) return message_type::compact_filter_checkpoint;
    if (command_ == compact_filter_headers::command) return message_type::compact_filter_headers;
    if (command_ == compact_filter_proof::command) return message_type::compact_filter_proof;
    if (command_ == compact_filter_range::command) return message_type::compact_filter_range;
#endif
    if (command_ == double_spend_proof::command) return message_type::double_spend_proof;
    if (command_ == fee_filter::command) return message_type::fee_filter;
    if (command_ == filter_add::command) return message_type::filter_add;
    if (command_ == filter_clear::command) return message_type::filter_clear;
    if (command_ == filter_load::command) return message_type::filter_load;
    if (command_ == get_address::command) return message_type::get_address;
    if (command_ == get_block_transactions::command) return message_type::get_block_transactions;
    if (command_ == get_blocks::command) return message_type::get_blocks;
#if defined(KTH_WITH_NEUTRINO)
    if (command_ == get_compact_filter_checkpoint::command) return message_type::get_compact_filter_checkpoint;
    if (command_ == get_compact_filter_headers::command) return message_type::get_compact_filter_headers;
    if (command_ == get_compact_filter_proof::command) return message_type::get_compact_filter_proof;
    if (command_ == get_compact_filter_range::command) return message_type::get_compact_filter_range;
    if (command_ == get_compact_filters::command) return message_type::get_compact_filters;
#endif
    if (command_ == get_data::command) return message_type::get_data;
    if (command_ == get_headers::command) return message_type::get_headers;
    if (command_ == get_shv::command) return message_type::get_shv;
    if (command_ == headers::command) return message_type::headers;
    if (command_ == inventory::command) return message_type::inventory;
    if (command_ == memory_pool::command) return message_type::memory_pool;
    if (command_ == merkle_block::command) return message_type::merkle_block;
    if (command_ == not_found::command) return message_type::not_found;
    if (command_ == ping::command) return message_type::ping;
    if (command_ == pong::command) return message_type::pong;
    if (command_ == reject::command) return message_type::reject;
    if (command_ == send_compact::command) return message_type::send_compact;
    if (command_ == send_headers::command) return message_type::send_headers;
    if (command_ == shv::command) return message_type::shv;
    if (command_ == transaction::command) return message_type::transaction;
    if (command_ == verack::command) return message_type::verack;
    if (command_ == version::command) return message_type::version;
    if (command_ == xverack::command) return message_type::xverack;
    if (command_ == xversion::command) return message_type::xversion;

    return message_type::unknown;
}

uint32_t heading::magic() const {
    return magic_;
}

void heading::set_magic(uint32_t value) {
    magic_ = value;
}

std::string& heading::command() {
    return command_;
}

std::string const& heading::command() const {
    return command_;
}

void heading::set_command(std::string_view value) {
    command_ = value;
}

uint32_t heading::payload_size() const {
    return payload_size_;
}

void heading::set_payload_size(uint32_t value) {
    payload_size_ = value;
}

uint32_t heading::checksum() const {
    return checksum_;
}

void heading::set_checksum(uint32_t value) {
    checksum_ = value;
}

} // namespace kth::domain::message
