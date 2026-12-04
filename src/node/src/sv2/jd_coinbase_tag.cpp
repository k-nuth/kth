// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sv2/jd_coinbase_tag.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <string>
#include <vector>

#include <kth/node/mining/work.hpp>

namespace kth::node::sv2 {

namespace {

// A word this long made only of base58, hex or CashAddr characters may be an
// address pasted without its prefix.
constexpr size_t address_like_word = 20;
constexpr std::string_view base58_characters =
    "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
constexpr std::string_view cashaddr_characters = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";

// Version, the one input's count, its null outpoint, and the one-byte length of
// a scriptSig of at most 100 bytes.
constexpr size_t coinbase_script_offset = 4 + 1 + 36 + 1;

// Push opcodes: 0x01 to 0x4b push that many bytes; the next three read the
// size from the one, two or four bytes that follow.
constexpr uint8_t largest_direct_push = 0x4b;
constexpr uint8_t push_one_size = 0x4c;
constexpr uint8_t push_two_size = 0x4d;
constexpr uint8_t push_four_size = 0x4e;

bool name_character(char character) {
    auto const byte = static_cast<unsigned char>(character);
    return std::isalnum(byte) != 0 || character == ' ' || character == '.'
        || character == '_' || character == '-';
}

bool address_like(std::string_view word) {
    if (word.size() < address_like_word) return false;
    auto const all_in = [word](std::string_view alphabet, bool lower) {
        return std::all_of(word.begin(), word.end(), [&](char character) {
            auto const byte = static_cast<unsigned char>(character);
            auto const compared = lower ? static_cast<char>(std::tolower(byte)) : character;
            return alphabet.find(compared) != std::string_view::npos;
        });
    };
    bool const hex = std::all_of(word.begin(), word.end(), [](char character) {
        return std::isxdigit(static_cast<unsigned char>(character)) != 0;
    });
    // CashAddr is written in either case; its alphabet is lower case.
    return hex || all_in(base58_characters, false) || all_in(cashaddr_characters, true);
}

// The chain line of `data` when it is a share-chain tag: the marker line,
// then the operator, node and chain lines.
std::optional<std::string> chain_line_of(byte_span data) {
    std::string_view const text(reinterpret_cast<char const*>(data.data()), data.size());
    if ( ! text.starts_with(share_chain_tag_marker)
        || text.size() == share_chain_tag_marker.size()
        || static_cast<uint8_t>(text[share_chain_tag_marker.size()]) != share_chain_tag_separator) {
        return std::nullopt;
    }
    std::vector<std::string_view> lines;
    size_t start = 0;
    for (;;) {
        auto const end = text.find(static_cast<char>(share_chain_tag_separator), start);
        lines.push_back(text.substr(start, end - start));
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    if (lines.size() < 4) return std::nullopt;
    auto const chain = lines[3];
    if (chain.empty() || ! share_chain_name(chain, max_share_chain_line)) return std::nullopt;
    return std::string(chain);
}

} // namespace

bool share_chain_name(std::string_view name, size_t max_length) {
    if (name.size() > max_length) return false;
    if ( ! std::all_of(name.begin(), name.end(), name_character)) return false;
    size_t start = 0;
    for (;;) {
        auto const end = name.find(' ', start);
        if (address_like(name.substr(start, end - start))) return false;
        if (end == std::string_view::npos) return true;
        start = end + 1;
    }
}

std::string share_chain_operator(std::string_view coinbase_tag) {
    auto const first = coinbase_tag.find_first_not_of(" \t");
    auto name = first == std::string_view::npos ? std::string_view{} : coinbase_tag.substr(first);
    // The name rules allow ASCII alone, so a byte is a character here: a cut
    // inside a longer UTF-8 character leaves bytes the rules refuse.
    name = name.substr(0, max_share_chain_operator);
    auto const last = name.find_last_not_of(" \t");
    name = last == std::string_view::npos ? std::string_view{} : name.substr(0, last + 1);
    if (name.empty() || ! share_chain_name(name, max_share_chain_operator)) {
        return std::string(unknown_operator);
    }
    return std::string(name);
}

std::string share_chain_node(std::string_view software, std::string_view version) {
    auto const room = max_share_chain_node;
    auto const trim_end = [](std::string_view text) {
        auto const last = text.find_last_not_of(' ');
        return last == std::string_view::npos ? std::string_view{} : text.substr(0, last + 1);
    };
    std::string line(software);
    if ( ! version.empty()) {
        if ( ! line.empty()) line += ' ';
        line += version;
    }
    if (line.size() > room) {
        // As a pool fits its own node line: the version stays whole and the
        // name is cut; when the version alone leaves the name no room, the
        // whole line is cut. ASCII alone passes the name rules, so a byte is
        // a character here.
        auto const name_room = room > version.size() + 1 ? room - version.size() - 1 : 0;
        auto const name = trim_end(software.substr(0, name_room));
        line = ! version.empty() && ! name.empty()
            ? std::format("{} {}", name, version)
            : std::string(trim_end(std::string_view(line).substr(0, room)));
    }
    if ( ! line.empty() && share_chain_name(line, room)) return line;
    if ( ! software.empty() && share_chain_name(software, room)) return std::string(software);
    return std::string(unknown_operator);
}

std::optional<std::string> share_chain_line(data_chunk const& coinbase_tx_prefix,
    data_chunk const& coinbase_tx_suffix, size_t extranonce_size) {
    auto const& prefix = coinbase_tx_prefix;
    // A coinbase has one input; its scriptSig fits a one-byte length.
    if (prefix.size() < coinbase_script_offset || prefix[4] != 1) return std::nullopt;
    size_t const script_size = prefix[coinbase_script_offset - 1];
    if (script_size > mining::coinbase_script_limit) return std::nullopt;
    size_t const before = prefix.size() - coinbase_script_offset;
    if (extranonce_size > script_size || before > script_size - extranonce_size) {
        return std::nullopt;
    }
    size_t const after = script_size - before - extranonce_size;
    if (after > coinbase_tx_suffix.size()) return std::nullopt;

    // The scriptSig as a miner completes it. The extranonce bytes are zeros
    // here: a push that holds them keeps its size, and no tag is inside them.
    data_chunk script(prefix.begin() + coinbase_script_offset, prefix.end());
    script.insert(script.end(), extranonce_size, uint8_t{0});
    script.insert(script.end(), coinbase_tx_suffix.begin(),
        coinbase_tx_suffix.begin() + static_cast<std::ptrdiff_t>(after));

    size_t at = 0;
    auto const take = [&](size_t bytes) -> std::optional<size_t> {
        if (bytes > script.size() - at) return std::nullopt;
        size_t value = 0;
        for (size_t i = 0; i < bytes; ++i) value |= size_t{script[at + i]} << (8 * i);
        at += bytes;
        return value;
    };
    while (at < script.size()) {
        auto const code = script[at++];
        std::optional<size_t> size;
        if (code >= 1 && code <= largest_direct_push) size = code;
        else if (code == push_one_size) size = take(1);
        else if (code == push_two_size) size = take(2);
        else if (code == push_four_size) size = take(4);
        // Any other operation carries no data.
        else continue;
        // A push that runs past the scriptSig ends the reading: nothing after
        // it can be told apart from its data.
        if ( ! size || *size > script.size() - at) return std::nullopt;
        auto const data = byte_span(script).subspan(at, *size);
        at += *size;
        if (auto line = chain_line_of(data)) return line;
    }
    return std::nullopt;
}

data_chunk share_chain_tag(std::string_view operator_line, std::string_view node_line,
    std::string_view chain_line) {
    if ( ! share_chain_name(operator_line, max_share_chain_operator)) operator_line = {};
    if ( ! share_chain_name(node_line, max_share_chain_node)) node_line = {};
    data_chunk tag(share_chain_tag_marker.begin(), share_chain_tag_marker.end());
    for (auto const line : {operator_line, node_line, chain_line}) {
        tag.push_back(share_chain_tag_separator);
        tag.insert(tag.end(), line.begin(), line.end());
    }
    return tag;
}

} // namespace kth::node::sv2
