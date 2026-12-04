// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <kth/node/mining/work.hpp>
#include <kth/node/sv2/jd_coinbase_tag.hpp>

using namespace kth;
using namespace kth::node::sv2;

namespace {

data_chunk bytes(std::string_view text) {
    return data_chunk(text.begin(), text.end());
}

// The marker line, then `lines`, each after a 0x0F.
data_chunk tag(std::initializer_list<std::string_view> lines) {
    auto out = bytes(share_chain_tag_marker);
    for (auto const line : lines) {
        out.push_back(share_chain_tag_separator);
        out.insert(out.end(), line.begin(), line.end());
    }
    return out;
}

data_chunk push(data_chunk const& data) {
    data_chunk out{static_cast<uint8_t>(data.size())};
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

data_chunk concat(std::initializer_list<data_chunk> parts) {
    data_chunk out;
    for (auto const& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

struct coinbase_parts {
    data_chunk prefix;
    data_chunk suffix;
};

// A pool job's coinbase split around the extranonce: `before` is the
// scriptSig up to the extranonce, `after` the scriptSig after it.
coinbase_parts coinbase(data_chunk const& before, size_t extranonce, data_chunk const& after) {
    coinbase_parts parts;
    parts.prefix = {2, 0, 0, 0, 1};
    parts.prefix.insert(parts.prefix.end(), 32, uint8_t{0});
    parts.prefix.insert(parts.prefix.end(), 4, uint8_t{0xff});
    parts.prefix.push_back(static_cast<uint8_t>(before.size() + extranonce + after.size()));
    parts.prefix.insert(parts.prefix.end(), before.begin(), before.end());
    parts.suffix = after;
    // Sequence, one output of one satoshi to OP_TRUE, locktime.
    parts.suffix.insert(parts.suffix.end(),
        {0xff, 0xff, 0xff, 0xff, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0x51, 0, 0, 0, 0});
    return parts;
}

// The scriptSig P2Pool builds: the height, the aux flags, the extranonce push,
// the nanosecond time, then `tag_push` (one push holding the tag).
coinbase_parts p2pool(data_chunk const& tag_push, size_t extranonce = 12) {
    data_chunk const before{0x02, 0x10, 0x27, 0x01, 0x00, static_cast<uint8_t>(extranonce)};
    data_chunk const nsecs{0x08, 1, 2, 3, 4, 5, 6, 7, 8};
    return coinbase(before, extranonce, concat({nsecs, tag_push}));
}

std::optional<std::string> chain_of(coinbase_parts const& parts, size_t extranonce = 12) {
    return share_chain_line(parts.prefix, parts.suffix, extranonce);
}

} // namespace

TEST_CASE("sv2 JD reads the share chain from the tag of a pool job", "[sv2 jd]") {
    STATIC_REQUIRE(max_share_chain_line == 6);
    auto const pool_tag = tag({"pool", "p2pool 0.1", "q7xnyd"});
    // P2Pool writes its tag after the extranonce, in the suffix.
    REQUIRE(chain_of(p2pool(push(pool_tag))) == "q7xnyd");
    // The extranonce is the channel's whole one: its prefix and what miners roll.
    REQUIRE(chain_of(p2pool(push(pool_tag), 16), 16) == "q7xnyd");
    REQUIRE(chain_of(p2pool(push(tag({"", "", "q7xnyd"})))) == "q7xnyd");
    // Lines after the chain line are allowed.
    REQUIRE(chain_of(p2pool(push(tag({"pool", "node", "q7xnyd", "later", ""})))) == "q7xnyd");
    // A tag before the extranonce is read too.
    auto const in_prefix = coinbase(concat({data_chunk{0x01, 0x0b}, push(pool_tag),
        data_chunk{12}}), 12, {});
    REQUIRE(chain_of(in_prefix) == "q7xnyd");
    // Pushes of every size opcode and operations that push nothing are read
    // past, and a tag in a push of any size opcode is read.
    for (auto const& opcode : {data_chunk{0x4c, 20}, data_chunk{0x4d, 20, 0},
            data_chunk{0x4e, 20, 0, 0, 0}}) {
        CAPTURE(opcode.front());
        REQUIRE(chain_of(p2pool(concat({opcode, data_chunk(20, 'x'), data_chunk{0x00, 0x61},
            push(pool_tag)}))) == "q7xnyd");
        auto sized = opcode;
        sized[1] = static_cast<uint8_t>(pool_tag.size());
        REQUIRE(chain_of(p2pool(concat({sized, pool_tag}))) == "q7xnyd");
    }
    // The first share-chain tag counts; a push that is none is passed over.
    REQUIRE(chain_of(p2pool(concat({push(bytes("/kth/")), push(tag({"a", "b", ""})),
        push(pool_tag), push(tag({"a", "b", "p8xnyd"}))}))) == "q7xnyd");
}

TEST_CASE("sv2 JD names no share chain for a job without a valid tag", "[sv2 jd]") {
    REQUIRE_FALSE(chain_of(p2pool({})));
    REQUIRE_FALSE(chain_of(p2pool(push(bytes("/CyberAshven Knuth/")))));
    REQUIRE_FALSE(chain_of(p2pool(push(bytes(share_chain_tag_marker)))));
    REQUIRE_FALSE(chain_of(p2pool(push(bytes("P2Poolv2 pool node q7xnyd")))));
    REQUIRE_FALSE(chain_of(p2pool(push(concat({bytes("p2poolv2"), {share_chain_tag_separator},
        bytes("a"), {share_chain_tag_separator}, bytes("b"), {share_chain_tag_separator},
        bytes("q7xnyd")})))));
    // Fewer than the operator, node and chain lines.
    REQUIRE_FALSE(chain_of(p2pool(push(tag({"pool", "node"})))));
    REQUIRE_FALSE(chain_of(p2pool(push(tag({"pool", "node", ""})))));
    REQUIRE_FALSE(chain_of(p2pool(push(tag({"pool", "node", "q7x@yd"})))));
    REQUIRE_FALSE(chain_of(p2pool(push(tag({"pool", "node", "q7xnydq"})))));
}

TEST_CASE("sv2 JD reads no share chain from a malformed pool coinbase", "[sv2 jd]") {
    auto const pool_tag = push(tag({"pool", "node", "q7xnyd"}));
    auto const parts = p2pool(pool_tag);
    REQUIRE(chain_of(parts) == "q7xnyd");

    // Shorter than the scriptSig length.
    data_chunk const short_prefix(parts.prefix.begin(), parts.prefix.begin() + 41);
    REQUIRE_FALSE(share_chain_line(short_prefix, parts.suffix, 12));
    REQUIRE_FALSE(share_chain_line({}, parts.suffix, 0));
    // Not one input.
    auto two_inputs = parts;
    two_inputs.prefix[4] = 2;
    REQUIRE_FALSE(chain_of(two_inputs));
    // A scriptSig past the consensus limit.
    auto too_long = parts;
    too_long.prefix[41] = static_cast<uint8_t>(node::mining::coinbase_script_limit + 1);
    REQUIRE_FALSE(chain_of(too_long));
    // An extranonce that does not fit the scriptSig the prefix announces.
    size_t const script_size = parts.prefix[41];
    REQUIRE_FALSE(chain_of(parts, script_size + 1));
    REQUIRE_FALSE(chain_of(parts, script_size - (parts.prefix.size() - 42) + 1));
    // A suffix shorter than the rest of the scriptSig.
    auto cut = parts;
    cut.suffix.resize(9 + pool_tag.size() - 1);
    REQUIRE_FALSE(chain_of(cut));
    // A push that runs past the scriptSig, or a size the scriptSig cuts off.
    for (auto const& last : {data_chunk{0x20, 'P', '2'}, data_chunk{0x4c}, data_chunk{0x4d, 1},
            data_chunk{0x4e, 1, 0, 0}}) {
        CAPTURE(last.front());
        REQUIRE_FALSE(chain_of(p2pool(last)));
    }
    // Nothing after a push that runs past the scriptSig is read.
    REQUIRE_FALSE(chain_of(p2pool(concat({data_chunk{0x4d, 0xff, 0xff}, pool_tag}))));
}

TEST_CASE("sv2 JD share-chain lines follow the pool's name rules", "[sv2 jd]") {
    REQUIRE(share_chain_name("", max_share_chain_operator));
    REQUIRE(share_chain_name("CyberAshven", max_share_chain_operator));
    REQUIRE(share_chain_name("Cyber Ashven-1.0_x", max_share_chain_operator));
    REQUIRE(share_chain_name(std::string(24, '-'), max_share_chain_operator));
    REQUIRE_FALSE(share_chain_name(std::string(25, '-'), max_share_chain_operator));
    REQUIRE_FALSE(share_chain_name(std::string(24, '-'), max_share_chain_node));
    for (std::string_view const text : {"a@b", "a:b", "a/b", "a,b", "a\tb", "caf\xc3\xa9"}) {
        CAPTURE(text);
        REQUIRE_FALSE(share_chain_name(text, max_share_chain_operator));
    }
    REQUIRE_FALSE(share_chain_name(std::string_view("a\x0f" "b"), max_share_chain_operator));
    // A word of 20 or more base58, hex or CashAddr characters may be an
    // address; one character less, or one character outside them, is a name.
    REQUIRE_FALSE(share_chain_name("1BoatSLRHtKNngkdXEeo", max_share_chain_operator));
    REQUIRE(share_chain_name("1BoatSLRHtKNngkdXEe", max_share_chain_operator));
    REQUIRE_FALSE(share_chain_name("pay 1BoatSLRHtKNngkdXEeo", max_share_chain_operator));
    REQUIRE_FALSE(share_chain_name("DEADBEEF0123456789ab", max_share_chain_operator));
    REQUIRE_FALSE(share_chain_name("qqs3e0lnydqqs3e0lnyd", max_share_chain_operator));
    REQUIRE_FALSE(share_chain_name("QQS3E0LNYDQQS3E0LNYD", max_share_chain_operator));
    REQUIRE(share_chain_name("CyberAshven_Knuth_node", max_share_chain_operator));
    REQUIRE(share_chain_name("qqs3e0lnydqqs3e0lny", max_share_chain_operator));
}

TEST_CASE("sv2 JD fits sv2.coinbase_tag to the operator line and never refuses it", "[sv2 jd]") {
    SECTION("a name that fits is the operator line, without the spaces at its ends") {
        REQUIRE(share_chain_operator("CyberAshven") == "CyberAshven");
        REQUIRE(share_chain_operator("  CyberAshven \t") == "CyberAshven");
        REQUIRE(share_chain_operator(std::string(24, '-')) == std::string(24, '-'));
    }
    SECTION("a longer name is cut to 24 characters, without the space the cut leaves") {
        REQUIRE(share_chain_operator("This Pool Name Is Too Long") == "This Pool Name Is Too Lo");
        REQUIRE(share_chain_operator("Twenty-Three-Characters Pool") == "Twenty-Three-Characters");
        // A character the rules refuse past the cut goes with the cut.
        REQUIRE(share_chain_operator("Longest-Operator-Name-24 @home")
            == "Longest-Operator-Name-24");
    }
    SECTION("an empty name, or one the name rules leave out, is the unknown operator") {
        REQUIRE(share_chain_operator("") == unknown_operator);
        REQUIRE(share_chain_operator("   ") == unknown_operator);
        REQUIRE(share_chain_operator("/CyberAshven Knuth/") == unknown_operator);
        REQUIRE(share_chain_operator("pool@example.com") == unknown_operator);
        REQUIRE(share_chain_operator("caf\xc3\xa9") == unknown_operator);
        // The cut leaves 24 CashAddr characters: an address pasted without
        // its prefix.
        REQUIRE(share_chain_operator("qpm2qsznhks23z7629mms6s4cwef74vcwvy22gdx6a")
            == unknown_operator);
        // A cut inside a two-byte character leaves a byte the rules refuse.
        REQUIRE(share_chain_operator(std::string(23, 'a') + "\xc3\xa9") == unknown_operator);
    }
    SECTION("the operator line always passes the name rules") {
        for (std::string_view const text : {"", "CyberAshven", "This Pool Name Is Too Long",
                 "/CyberAshven Knuth/", "pool@example.com"}) {
            CAPTURE(text);
            auto const line = share_chain_operator(text);
            REQUIRE_FALSE(line.empty());
            REQUIRE(share_chain_name(line, max_share_chain_operator));
        }
    }
}

TEST_CASE("sv2 JD fills the node line from the node software and never leaves it empty", "[sv2 jd]") {
    SECTION("the software and its version, as they are when they fit") {
        REQUIRE(share_chain_node("Knuth", "0.81.0") == "Knuth 0.81.0");
        REQUIRE(share_chain_node("Knuth", "0.0.0-dev") == "Knuth 0.0.0-dev");
        REQUIRE(share_chain_node("Knuth", "") == "Knuth");
    }
    SECTION("a longer line keeps the version whole and cuts the name") {
        REQUIRE(share_chain_node("Bitcoin Cash Node", "29.2.1") == "Bitcoin Cash Nod 29.2.1");
    }
    SECTION("a version that leaves the name no room is cut with the line") {
        REQUIRE(share_chain_node("Knuth", "1.7.0-nightly.2026-12-04") == "Knuth 1.7.0-nightly.202");
    }
    SECTION("a line the name rules leave out gives the software, then the unknown name") {
        REQUIRE(share_chain_node("Knuth", "0.0.0-dev+abc") == "Knuth");
        REQUIRE(share_chain_node("Kn/uth", "1+2") == unknown_operator);
        REQUIRE(share_chain_node("", "") == unknown_operator);
    }
    SECTION("the node line always passes the name rules") {
        using software_version = std::pair<std::string_view, std::string_view>;
        for (auto const& [software, version] : {software_version{"Knuth", "0.81.0"},
                 software_version{"Bitcoin Cash Node", "29.2.1"},
                 software_version{"Knuth", "1.7.0-nightly.2026-12-04"},
                 software_version{"Knuth", "0.0.0-dev+abc"}, software_version{"", ""}}) {
            CAPTURE(software, version);
            auto const line = share_chain_node(software, version);
            REQUIRE_FALSE(line.empty());
            REQUIRE(share_chain_name(line, max_share_chain_node));
        }
    }
}

TEST_CASE("sv2 JD writes the share-chain tag the pool checks", "[sv2 jd]") {
    REQUIRE(share_chain_tag("CyberAshven", "Knuth 0.81.0", "q7xnyd")
        == tag({"CyberAshven", "Knuth 0.81.0", "q7xnyd"}));
    // A line the name rules refuse is written empty, so the pool reads the rest.
    REQUIRE(share_chain_tag("/CyberAshven Knuth/", "Knuth 0.81.0", "q7xnyd")
        == tag({"", "Knuth 0.81.0", "q7xnyd"}));
    REQUIRE(share_chain_tag("CyberAshven", std::string(24, '-'), "q7xnyd")
        == tag({"CyberAshven", "", "q7xnyd"}));
    REQUIRE(share_chain_tag("", "", "q7xnyd") == tag({"", "", "q7xnyd"}));

    // The longest lines fill the pool's 64 bytes, and the tag reads back.
    std::string_view const longest_operator = "Long_Operator_Name_24chr";
    std::string_view const longest_node = "Knuth 0.81.0 node_23chr";
    REQUIRE(longest_operator.size() == max_share_chain_operator);
    REQUIRE(longest_node.size() == max_share_chain_node);
    auto const longest = share_chain_tag(longest_operator, longest_node, "q7xnyd");
    REQUIRE(longest.size() == max_share_chain_tag);
    REQUIRE(longest == tag({longest_operator, longest_node, "q7xnyd"}));
    REQUIRE(chain_of(p2pool(push(longest))) == "q7xnyd");
    REQUIRE(longest.size() <= node::mining::max_coinbase_tag_push_size);
}
