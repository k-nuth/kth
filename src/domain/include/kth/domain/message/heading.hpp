// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_DOMAIN_MESSAGE_HEADING_HPP
#define KTH_DOMAIN_MESSAGE_HEADING_HPP

#include <cstddef>
#include <cstdint>
#include <istream>
#include <string>
#include <string_view>


#include <kth/domain/constants.hpp>
#include <kth/domain/define.hpp>
#include <kth/infrastructure/math/checksum.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/infrastructure/utility/data.hpp>


#include <kth/domain/concepts.hpp>

namespace kth::domain::message {

enum class message_type {
    unknown,
    address,
    alert,
    block,
    block_transactions,
    compact_block,
#if defined(KTH_WITH_NEUTRINO)
    compact_filter,
    compact_filter_checkpoint,
    compact_filter_headers,
    compact_filter_proof,
    compact_filter_range,
#endif
    double_spend_proof,
    fee_filter,
    filter_add,
    filter_clear,
    filter_load,
    get_address,
    get_block_transactions,
    get_blocks,
#if defined(KTH_WITH_NEUTRINO)
    get_compact_filter_checkpoint,
    get_compact_filter_headers,
    get_compact_filter_proof,
    get_compact_filter_range,
    get_compact_filters,
#endif
    get_data,
    get_headers,
    get_shv,
    headers,
    inventory,
    memory_pool,
    merkle_block,
    not_found,
    ping,
    pong,
    reject,
    send_compact,
    send_headers,
    shv,
    transaction,
    verack,
    version,
    xverack,
    xversion
};

struct KD_API heading {
    static
    size_t maximum_size();

    // For a caller that has only the wire identifier: the network is the one
    // the identifier is the default of, which a node told to use another
    // identifier is not on. Such a node knows its network; see below.
    static
    size_t maximum_payload_size(uint32_t version, uint32_t magic, bool is_chipnet);

    static
    size_t maximum_payload_size(uint32_t version, domain::config::network network);

    static
    size_t satoshi_fixed_size();

    heading() = default;
    heading(uint32_t magic, std::string_view command, uint32_t payload_size, uint32_t checksum);

    [[nodiscard]]
    friend bool operator==(heading const&, heading const&) = default;

    [[nodiscard]]
    uint32_t magic() const;

    void set_magic(uint32_t value);

    std::string& command();

    [[nodiscard]]
    std::string const& command() const;

    void set_command(std::string_view value);

    [[nodiscard]]
    uint32_t payload_size() const;

    void set_payload_size(uint32_t value);

    [[nodiscard]]
    uint32_t checksum() const;

    void set_checksum(uint32_t value);

    [[nodiscard]]
    message_type type() const;

    static
    expect<heading> from_data(byte_reader& reader, uint32_t /*version*/);

    [[nodiscard]]
    data_chunk to_data() const;

    [[nodiscard]]
    expect<void> to_data(byte_writer& writer) const noexcept;

    // Instance-side wrapper so the type satisfies `kth::Serializable`
    // and can flow through `kth::to_data_chunk`. Headings are a fixed
    // shape (magic + command_size + payload_size + checksum), so this
    // just forwards to the static formula.
    [[nodiscard]]
    size_t serialized_size() const {
        return satoshi_fixed_size();
    }


private:
    uint32_t magic_{0};
    std::string command_;
    uint32_t payload_size_{0};
    uint32_t checksum_{0};
};

} // namespace kth::domain::message

#endif
