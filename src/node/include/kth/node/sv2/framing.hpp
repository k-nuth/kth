// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_SV2_FRAMING_HPP
#define KTH_NODE_SV2_FRAMING_HPP

#include <kth/node/sv2/feature.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include <kth/domain/constants/bch.hpp>
#include <kth/infrastructure/error.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>

// Stratum V2 message framing. This is the plaintext frame that the Noise
// transport later wraps: a 6-byte header followed by the message payload. All
// integers are little-endian. See sv2-spec 04-Protocol-Overview.

namespace kth::node::sv2 {

// A U24 is the one SV2 fixed-width integer that byte_reader / byte_writer do not
// already cover; the rest (U8, U16, U32, U64) are their little-endian reads and
// writes. Used by the frame header (msg_length) and the B0_16M length prefix.
constexpr uint32_t u24_max = 0xffffffu;

// BCH large templates ("LT"). Experimental, not in the SV2 extension registry.
// The channel bit is separate: Mining messages of this extension go out as 0xCC54.
inline constexpr uint16_t large_templates_extension = 0x4C54;

// CashTokens Merge-Mining Disclosure. This node grants and requests it on no
// connection, so a frame of it always closes (CHIP-2026-12 handshake rule 5).
// The channel bit is separate: Mining messages go out as 0xCD4D.
inline constexpr uint16_t merge_mining_disclosure_extension = 0x4D4D;

// The largest coinbase a block may hold: the consensus transaction size limit.
// The CHIP calls it max_coinbase_size; kth::max_coinbase_size is the coinbase
// script limit, so this one names the whole transaction. Chunked coinbase
// bytes are bounded by it (CHIP-2026-12 0x4C54 chunking rule 6), checked
// before they are kept.
inline constexpr size_t max_coinbase_tx_size = max_tx_size;

// Chunking rule 5 for a coinbase sequence: at most
// max(16, ceil(max_coinbase_size / 65,535) + 1) chunks.
inline constexpr size_t coinbase_chunk_cap = std::max(size_t{16}, (max_coinbase_tx_size + 65534) / 65535 + 1);
static_assert(coinbase_chunk_cap == 17);

[[nodiscard]]
expect<void> write_u24(byte_writer& sink, uint32_t value);

[[nodiscard]]
expect<uint32_t> read_u24(byte_reader& source);

// SV2 message frame header: extension_type (U16), msg_type (U8), msg_length
// (U24). The high bit of extension_type is the channel_msg flag; the low 15
// bits are the extension id.
struct message_header {
    static constexpr size_t size = 6;
    static constexpr uint16_t channel_msg_flag = 0x8000u;

    uint16_t extension_type = 0;
    uint8_t msg_type = 0;
    uint32_t msg_length = 0;   // U24: must be <= u24_max

    [[nodiscard]]
    bool channel_msg() const {
        return (extension_type & channel_msg_flag) != 0;
    }

    // The extension id with the channel_msg flag cleared.
    [[nodiscard]]
    uint16_t extension() const {
        return extension_type & static_cast<uint16_t>(~channel_msg_flag);
    }

    [[nodiscard]]
    size_t serialized_size() const {
        return size;
    }

    [[nodiscard]]
    expect<void> to_data(byte_writer& sink) const;

    [[nodiscard]]
    static expect<message_header> from_data(byte_reader& source);
};

// Header extension field for a message type. Base messages leave the low 15
// bits clear. A message that names `extension_id` is framed in that extension.
// The channel bit is still taken from `channel_message`.
template <typename Message>
constexpr uint16_t framed_extension_type() {
    uint16_t value = 0;
    if constexpr (requires { Message::extension_id; }) value = Message::extension_id;
    if constexpr (requires { Message::channel_message; }) {
        if (Message::channel_message) {
            value = static_cast<uint16_t>(value | message_header::channel_msg_flag);
        }
    }
    return value;
}

} // namespace kth::node::sv2

#endif // KTH_NODE_SV2_FRAMING_HPP
