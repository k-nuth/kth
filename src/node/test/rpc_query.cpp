// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain.hpp>
#include <kth/infrastructure/formats/bitcoin.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/utility/byte_reader.hpp>
#include <kth/node/rpc/query.hpp>

using namespace kth;
using namespace kth::node::rpc;

namespace {
// encode_hash(null_hash) — 64 zero hex chars.
constexpr auto zeros = "0000000000000000000000000000000000000000000000000000000000000000";
} // namespace

// Start Test Suite: rpc query tests

TEST_CASE("render_blockchain_info serializes the getblockchaininfo fields", "[rpc query]") {
    REQUIRE(render_blockchain_info({
                .chain = "Mainnet",
                .blocks = 12u,
                .headers = 12u,
                .best_block_hash = null_hash,
                .difficulty = 1.0,
                .median_time = 1000u,
                .chain_work = uint256_t{0x1234},
                .size_on_disk = 4096u,
                .initial_block_download = false}) ==
        std::string(R"({"chain":"Mainnet","blocks":12,"headers":12,"bestblockhash":")") + zeros +
        R"(","difficulty":1.0,"mediantime":1000,"verificationprogress":1.0,)"
        R"("initialblockdownload":false,)"
        R"("chainwork":"0000000000000000000000000000000000000000000000000000000000001234",)"
        R"("size_on_disk":4096,"pruned":false,"warnings":""})");
}

TEST_CASE("render_blockchain_info reports a node still syncing", "[rpc query]") {
    // A quarter of the header chain connected, and a tip the header index
    // cannot name yet: no chainwork rather than a made-up one.
    REQUIRE(render_blockchain_info({
                .chain = "Regtest",
                .blocks = 25u,
                .headers = 100u,
                .best_block_hash = null_hash,
                .difficulty = 2.5,
                .median_time = 7u,
                .chain_work = std::nullopt,
                .size_on_disk = 0u,
                .initial_block_download = true}) ==
        std::string(R"({"chain":"Regtest","blocks":25,"headers":100,"bestblockhash":")") + zeros +
        R"(","difficulty":2.5,"mediantime":7,"verificationprogress":0.25,)"
        R"("initialblockdownload":true,"size_on_disk":0,"pruned":false,"warnings":""})");
}

TEST_CASE("render_blockchain_info reports pruning and the lowest block held", "[rpc query]") {
    blockchain_info info{
        .chain = "Regtest",
        .blocks = 1000u,
        .headers = 1000u,
        .best_block_hash = null_hash,
        .difficulty = 1.0,
        .median_time = 7u,
        .chain_work = std::nullopt,
        .size_on_disk = 0u,
        .initial_block_download = false};
    info.pruned = true;
    info.prune_height = 600u;
    auto const text = render_blockchain_info(info);
    REQUIRE(text.find(R"("size_on_disk":0,"pruned":true,"pruneheight":600,"warnings":"")") !=
        std::string::npos);
    // A pruning node whose tip the index cannot name gives no height rather
    // than a made-up one.
    info.prune_height = std::nullopt;
    REQUIRE(render_blockchain_info(info).find(R"("size_on_disk":0,"pruned":true,"warnings":"")") !=
        std::string::npos);
}

TEST_CASE("lowest_stored_height walks down while the parent's block is held", "[rpc query]") {
    // Heights 0 to 9; blocks are given their data as each case needs.
    blockchain::header_index index(64);
    std::vector<blockchain::header_index::index_t> at;
    hash_digest parent = null_hash;
    for (uint32_t height = 0; height < 10; ++height) {
        domain::chain::header const header{1, parent, null_hash, height * 600, 0x207fffff, height};
        auto const added = index.add(domain::chain::hash(header), header);
        REQUIRE(added.inserted);
        at.push_back(added.index);
        parent = index.get_hash(added.index);
    }
    auto const hold = [&](uint32_t from, uint32_t to) {
        for (auto height = from; height <= to; ++height) {
            index.set_block_pos(at[height], 0, 8 + height);
        }
    };

    // Only the tip held: its own height, as for a node that just pruned all below.
    hold(9, 9);
    REQUIRE(lowest_stored_height(index, at[9]) == 9u);
    // Heights 4 to 9 held: 4.
    hold(4, 8);
    REQUIRE(lowest_stored_height(index, at[9]) == 4u);
    // A gap at 3 stops the walk even with 0 to 2 held.
    hold(0, 2);
    REQUIRE(lowest_stored_height(index, at[9]) == 4u);
    REQUIRE(lowest_stored_height(index, at[2]) == 0u);
    // Every block held: genesis.
    hold(3, 3);
    REQUIRE(lowest_stored_height(index, at[9]) == 0u);
    REQUIRE(lowest_stored_height(index, at[0]) == 0u);
}

TEST_CASE("transaction_to_hex round-trips through the wire format", "[rpc query]") {
    domain::chain::transaction tx{1u, 7u, {}, {}};

    auto const hex = transaction_to_hex(tx);
    REQUIRE(hex.size() == tx.serialized_size(true) * 2u);

    auto const bytes = decode_base16(hex);
    REQUIRE(bytes.has_value());
    byte_reader reader(*bytes);
    auto const decoded = domain::chain::transaction::from_data(reader);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded->hash() == tx.hash());
}

TEST_CASE("render_hash_list serializes a JSON array of display hashes", "[rpc query]") {
    REQUIRE(render_hash_list({}) == "[]");
    REQUIRE(render_hash_list({null_hash, null_hash}) ==
        std::string("[\"") + zeros + "\",\"" + zeros + "\"]");
}

TEST_CASE("render_mempool_info serializes the getmempoolinfo fields", "[rpc query]") {
    blockchain::mempool_totals totals{/*size*/ 5u, /*bytes*/ 100u, /*total_fee*/ 200u};
    // A pool that has not been full asks the relay floor.
    REQUIRE(render_mempool_info(totals, 0u, 1000u) ==
        R"({"size":5,"bytes":100,"total_fee":200,"mempoolminfee":0.00001,"minrelaytxfee":0.00001})");
}

TEST_CASE("render_mempool_info: mempoolminfee is the pool's minimum, never below the floor", "[rpc query]") {
    blockchain::mempool_totals totals{/*size*/ 0u, /*bytes*/ 0u, /*total_fee*/ 0u};
    // Raised after an eviction.
    REQUIRE(render_mempool_info(totals, 5432u, 1000u) ==
        R"({"size":0,"bytes":0,"total_fee":0,"mempoolminfee":0.00005432,"minrelaytxfee":0.00001})");
    // Decayed below the floor: the floor.
    REQUIRE(render_mempool_info(totals, 999u, 1000u) ==
        R"({"size":0,"bytes":0,"total_fee":0,"mempoolminfee":0.00001,"minrelaytxfee":0.00001})");
    // A node that asks no fee.
    REQUIRE(render_mempool_info(totals, 0u, 0u) ==
        R"({"size":0,"bytes":0,"total_fee":0,"mempoolminfee":0,"minrelaytxfee":0})");
}

TEST_CASE("relay_floor_per_kb rounds the price per byte to whole satoshis per kB", "[rpc query]") {
    CHECK(relay_floor_per_kb(1.0f) == 1000u);
    CHECK(relay_floor_per_kb(2.5f) == 2500u);
    CHECK(relay_floor_per_kb(0.0f) == 0u);
    CHECK(relay_floor_per_kb(0.0004f) == 0u);
    CHECK(relay_floor_per_kb(0.0006f) == 1u);
    // A negative price asks nothing.
    CHECK(relay_floor_per_kb(-1.0f) == 0u);
}

TEST_CASE("render_mempool_entry serializes fields plus depends/spentby", "[rpc query]") {
    blockchain::mempool_entry_info entry{/*fee*/ 1000u, /*size*/ 250u, /*time*/ 42u};
    REQUIRE(render_mempool_entry(entry, {null_hash}, {}) ==
        std::string(R"({"fee":1000,"size":250,"time":42,"depends":[")") + zeros +
        R"("],"spentby":[]})");
}

TEST_CASE("header_to_hex serializes the 80-byte wire header", "[rpc query]") {
    domain::chain::header h{/*version*/ 2u, null_hash, null_hash,
                           /*timestamp*/ 1000u, /*bits*/ 0x1d00ffffu, /*nonce*/ 42u};

    auto const hex = header_to_hex(h);
    REQUIRE(hex == std::string("02000000") + zeros + zeros + "e8030000" + "ffff001d" + "2a000000");

    auto const bytes = decode_base16(hex);
    REQUIRE(bytes.has_value());
    REQUIRE(bytes->size() == 80u);
    byte_reader reader(*bytes);
    auto const decoded = domain::chain::header::from_data(reader);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == h);
}

TEST_CASE("render_block_header serializes the verbose header fields", "[rpc query]") {
    domain::chain::header h{/*version*/ 2u, null_hash, null_hash,
                           /*timestamp*/ 1000u, /*bits*/ 0x1d00ffffu, /*nonce*/ 42u};
    REQUIRE(render_block_header(h, /*height*/ 5u, null_hash, /*confirmations*/ 3) ==
        std::string(R"({"hash":")") + zeros + R"(","confirmations":3,"height":5,"version":2,)" +
        R"("previousblockhash":")" + zeros + R"(","merkleroot":")" + zeros + R"(",)" +
        R"("time":1000,"bits":"1d00ffff","nonce":42})");
}

namespace {
// One hash, 4423cfd2...0fc3, under each address form used below.
constexpr auto pkh_script = "76a9144423cfd20e8f5f10863ae31df5634620d36b0fc388ac";
constexpr auto sh_script = "a9144423cfd20e8f5f10863ae31df5634620d36b0fc387";

std::string valid(std::string_view address, std::string_view script, bool is_script, bool token_aware) {
    return std::string(R"({"isvalid":true,"address":")") + std::string(address) +
        R"(","scriptPubKey":")" + std::string(script) + R"(","isscript":)" +
        (is_script ? "true" : "false") + R"(,"istokenaware":)" + (token_aware ? "true" : "false") + "}";
}
} // namespace

TEST_CASE("render_validate_address describes P2PKH and P2SH addresses", "[rpc query]") {
    using domain::config::network;
    REQUIRE(render_validate_address("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", network::mainnet) ==
        valid("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", pkh_script, false, false));
    REQUIRE(render_validate_address("bitcoincash:ppzz8n7jp6847yyx8t33matrgcsdx6c0cvvwyry2nl", network::mainnet) ==
        valid("bitcoincash:ppzz8n7jp6847yyx8t33matrgcsdx6c0cvvwyry2nl", sh_script, true, false));
    REQUIRE(render_validate_address("bchreg:qpzz8n7jp6847yyx8t33matrgcsdx6c0cv99t2zdvc", network::regtest) ==
        valid("bchreg:qpzz8n7jp6847yyx8t33matrgcsdx6c0cv99t2zdvc", pkh_script, false, false));
    REQUIRE(render_validate_address("bchtest:ppzz8n7jp6847yyx8t33matrgcsdx6c0cvguqyxa5r", network::chipnet) ==
        valid("bchtest:ppzz8n7jp6847yyx8t33matrgcsdx6c0cvguqyxa5r", sh_script, true, false));
}

TEST_CASE("render_validate_address keeps the token-aware signal", "[rpc query]") {
    using domain::config::network;
    REQUIRE(render_validate_address("bitcoincash:zpzz8n7jp6847yyx8t33matrgcsdx6c0cvup2jd0h3", network::mainnet) ==
        valid("bitcoincash:zpzz8n7jp6847yyx8t33matrgcsdx6c0cvup2jd0h3", pkh_script, false, true));
    REQUIRE(render_validate_address("bchtest:rpzz8n7jp6847yyx8t33matrgcsdx6c0cv0kn6gmts", network::testnet4) ==
        valid("bchtest:rpzz8n7jp6847yyx8t33matrgcsdx6c0cv0kn6gmts", sh_script, true, true));
}

TEST_CASE("render_validate_address returns legacy and prefix-less input as cashaddr", "[rpc query]") {
    using domain::config::network;
    REQUIRE(render_validate_address("17DHrHvtmMRs9ciersFCPNhvJtryd5NWbT", network::mainnet) ==
        valid("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", pkh_script, false, false));
    REQUIRE(render_validate_address("mmjF9M1saNs7vjCGaSDaDHvFAtTgUNtfrJ", network::regtest) ==
        valid("bchreg:qpzz8n7jp6847yyx8t33matrgcsdx6c0cv99t2zdvc", pkh_script, false, false));
    REQUIRE(render_validate_address("qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", network::mainnet) ==
        valid("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", pkh_script, false, false));
    REQUIRE(render_validate_address("BITCOINCASH:QPZZ8N7JP6847YYX8T33MATRGCSDX6C0CVMTEVRFGZ", network::mainnet) ==
        valid("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", pkh_script, false, false));
}

TEST_CASE("render_validate_address pays a 32-byte script hash with P2SH32", "[rpc query]") {
    using domain::config::network;
    // Hash 000102...1f.
    REQUIRE(render_validate_address(
                "bitcoincash:pvqqzqsrqszsvpcgpy9qkrqdpc83qygjzv2p29shrqv35xcur50p7h2c7ctj5", network::mainnet) ==
        valid("bitcoincash:pvqqzqsrqszsvpcgpy9qkrqdpc83qygjzv2p29shrqv35xcur50p7h2c7ctj5",
              "aa20000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f87", true, false));
}

TEST_CASE("render_validate_address rejects other networks and non-addresses", "[rpc query]") {
    using domain::config::network;
    constexpr auto invalid = R"({"isvalid":false})";
    // Another network's cashaddr prefix, and another network's legacy version.
    REQUIRE(render_validate_address("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfgz", network::regtest) == invalid);
    REQUIRE(render_validate_address("bchtest:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvleatp707", network::regtest) == invalid);
    REQUIRE(render_validate_address("17DHrHvtmMRs9ciersFCPNhvJtryd5NWbT", network::chipnet) == invalid);
    REQUIRE(render_validate_address("mmjF9M1saNs7vjCGaSDaDHvFAtTgUNtfrJ", network::mainnet) == invalid);
    // A 32-byte public key hash, which no standard output pays to.
    REQUIRE(render_validate_address(
                "bitcoincash:qvqqzqsrqszsvpcgpy9qkrqdpc83qygjzv2p29shrqv35xcur50p77hk2ql29", network::mainnet) == invalid);
    // A broken checksum, and no address at all.
    REQUIRE(render_validate_address("bitcoincash:qpzz8n7jp6847yyx8t33matrgcsdx6c0cvmtevrfga", network::mainnet) == invalid);
    REQUIRE(render_validate_address("not an address", network::mainnet) == invalid);
}

TEST_CASE("render_block_header reports a block off the connected chain", "[rpc query]") {
    domain::chain::header h{/*version*/ 2u, null_hash, null_hash,
                           /*timestamp*/ 1000u, /*bits*/ 0x1d00ffffu, /*nonce*/ 42u};
    REQUIRE(render_block_header(h, /*height*/ 5u, null_hash, /*confirmations*/ -1).find(
        R"("confirmations":-1,"height":5,)") != std::string::npos);
}

TEST_CASE("render_mempool_accept serializes an allowed and a refused transaction", "[rpc query]") {
    hash_digest txid{};
    txid[0] = 0xab;
    auto const shown = encode_hash(txid);

    // 1000 satoshis over 226 bytes is 4424 satoshis per kB, truncated.
    mempool_accept_result allowed{.txid = txid, .allowed = true, .size = 226, .vsize = 226, .fee = 1000};
    REQUIRE(render_mempool_accept(allowed) ==
        R"([{"txid":")" + shown + R"(","allowed":true,"size":226,"vsize":226,)"
        R"("fees":{"base":0.00001,"effective-feerate":0.00004424}}])");

    // Heavy in signature checks: 20 of them weigh 1000 virtual bytes, and the
    // rate is per those, 1000 satoshis per kB.
    allowed.vsize = 1000;
    REQUIRE(render_mempool_accept(allowed) ==
        R"([{"txid":")" + shown + R"(","allowed":true,"size":226,"vsize":1000,)"
        R"("fees":{"base":0.00001,"effective-feerate":0.00001}}])");

    mempool_accept_result refused{.txid = txid, .reject_reason = "missing-inputs"};
    REQUIRE(render_mempool_accept(refused) ==
        R"([{"txid":")" + shown + R"(","allowed":false,"reject-reason":"missing-inputs"}])");

    refused.reject_reason = "18: txn-mempool-conflict";
    refused.reject_details = "double spend mempool";
    REQUIRE(render_mempool_accept(refused) ==
        R"([{"txid":")" + shown + R"(","allowed":false,"reject-reason":"18: txn-mempool-conflict",)"
        R"("reject-details":"double spend mempool"}])");
}

TEST_CASE("render_estimate_fee converts the per-byte fee to BCH per kB", "[rpc query]") {
    // The default 0.1 satoshi per byte is 100 satoshis per kB.
    REQUIRE(render_estimate_fee(0.1f) == render_estimate_fee(0.1000001f));
    REQUIRE(std::stod(render_estimate_fee(0.1f)) == 0.000001);
    REQUIRE(std::stod(render_estimate_fee(1.0f)) == 0.00001);
    REQUIRE(std::stod(render_estimate_fee(2.5f)) == 0.000025);
    REQUIRE(std::stod(render_estimate_fee(0.0f)) == 0.0);
}

namespace {

domain::chain::transaction parse_tx(std::string_view hex) {
    auto const bytes = decode_base16(hex);
    REQUIRE(bytes.has_value());
    byte_reader reader(*bytes);
    auto tx = domain::chain::transaction::from_data(reader, /*wire*/ true);
    REQUIRE(tx.has_value());
    return std::move(*tx);
}

bool contains(std::string const& text, std::string_view fragment) {
    return text.find(fragment) != std::string::npos;
}

constexpr auto regtest = domain::config::network::regtest;
constexpr auto flags = domain::machine::script_flags::all_rules;

} // namespace

TEST_CASE("render_transaction decodes a coinbase", "[rpc query]") {
    auto const tx = parse_tx(
        "02000000010000000000000000000000000000000000000000000000000000000000000000ffffffff0b016f0101062f"
        "41424c412fffffffff01dbf2052a010000001976a9146cafb31b9a10a61a992bf94af8db42bdb3a23b1488ac00000000");
    auto const json = render_transaction(tx, regtest, flags);
    CHECK(json.starts_with(
        R"({"txid":"ea1ef3a3b08cd52b724a45be4f2ad0efbf2506f18421fc924c7cdd1fa2a94e5d",)"
        R"("hash":"ea1ef3a3b08cd52b724a45be4f2ad0efbf2506f18421fc924c7cdd1fa2a94e5d",)"
        R"("version":2,"size":96,"locktime":0,)"
        R"("vin":[{"coinbase":"016f0101062f41424c412f","sequence":4294967295}],)"
        R"("vout":[{"value":50.00000219,"n":0,"scriptPubKey":{"asm":")"));
    CHECK(contains(json,
        R"("hex":"76a9146cafb31b9a10a61a992bf94af8db42bdb3a23b1488ac","reqSigs":1,"type":"pubkeyhash",)"
        R"("addresses":["bchreg:qpk2lvcmngg2vx5e90u547xmg27m8g3mzsj5p6rqer"]}}]})"));
}

TEST_CASE("render_transaction_verbose says whether the block it was read from is active", "[rpc query]") {
    auto const tx = parse_tx(
        "02000000010000000000000000000000000000000000000000000000000000000000000000ffffffff0b016f0101062f"
        "41424c412fffffffff01dbf2052a010000001976a9146cafb31b9a10a61a992bf94af8db42bdb3a23b1488ac00000000");
    auto const block_hash = domain::chain::block::genesis_regtest().hash();
    auto const quoted = R"("blockhash":")" + encode_hash(block_hash) + '"';

    auto const active = render_transaction_verbose(tx, regtest, flags,
        transaction_location{block_hash, 3, 1296688602});
    CHECK(contains(active, quoted +
        R"(,"confirmations":3,"time":1296688602,"blocktime":1296688602,"in_active_chain":true})"));

    // Off the connected chain there is nothing to count and no time to give.
    auto const stale = render_transaction_verbose(tx, regtest, flags,
        transaction_location{block_hash, -1, 1296688602});
    CHECK(contains(stale, quoted + R"(,"confirmations":0,"in_active_chain":false})"));
}

TEST_CASE("render_transaction decodes a spend with its inputs and outputs", "[rpc query]") {
    auto const tx = parse_tx(
        "02000000013cd49214320f36fd78fd8ed5daf9c25c95d392fbfd9c5e3d1b2da4fa6f7927f0000000006441a51a5935eb9d2b"
        "2c36aa9d1d1d855ee54fac0a1e8e3ef507a2f52eb4afa28997722a551b5449824e7a9cd30a4630881969ad5cb0612a5a8a16"
        "d8db0451581a2f4121028cffeaef2d58730ff8f558425a0fd37d37db7b7bf0679c4990581c4ea84389a6feffffff0280d1f0"
        "08000000001976a914ff5e8c6fe7e2dd7918232f05a4db1fe1239bb07d88aca51f1521010000001976a9147050b925878deb"
        "85c4713fc84b0a165dcde4bf8288ac6e000000");
    auto const json = render_transaction(tx, regtest, flags);
    CHECK(json.starts_with(
        R"({"txid":"227d72a23b337fbccc1a923fe8c0ed6ca7b17df50c44e680cc5a3c21e59949f0",)"
        R"("hash":"227d72a23b337fbccc1a923fe8c0ed6ca7b17df50c44e680cc5a3c21e59949f0",)"
        R"("version":2,"size":219,"locktime":110,)"
        R"("vin":[{"txid":"f027796ffaa42d1b3d5e9cfdfb92d3955cc2f9dad58efd78fd360f321492d43c","vout":0,)"
        R"("scriptSig":{"asm":")"));
    CHECK(contains(json, R"("hex":"41a51a5935eb9d2b2c36aa9d1d1d855ee54fac0a1e8e3ef507a2f52eb4afa28997722a551b)"
        R"(5449824e7a9cd30a4630881969ad5cb0612a5a8a16d8db0451581a2f4121028cffeaef2d58730ff8f558425a0fd37d37db7b)"
        R"(7bf0679c4990581c4ea84389a6"},"sequence":4294967294}],)"));
    CHECK(contains(json, R"("value":1.5,"n":0,)"));
    CHECK(contains(json, R"("addresses":["bchreg:qrl4arr0ul3d67gcyvhstfxmrlsj8xas05y033hq96"])"));
    CHECK(contains(json, R"("value":48.49999781,"n":1,)"));
    CHECK(contains(json, R"("addresses":["bchreg:qpc9pwf9s7x7hpwywylusjc2zewume9lsguuvvdnkl"])"));
}

TEST_CASE("render_block_verbose gives each transaction after the coinbase its fee", "[rpc query]") {
    auto const spend = parse_tx(
        "02000000013cd49214320f36fd78fd8ed5daf9c25c95d392fbfd9c5e3d1b2da4fa6f7927f0000000006441a51a5935eb9d2b"
        "2c36aa9d1d1d855ee54fac0a1e8e3ef507a2f52eb4afa28997722a551b5449824e7a9cd30a4630881969ad5cb0612a5a8a16"
        "d8db0451581a2f4121028cffeaef2d58730ff8f558425a0fd37d37db7b7bf0679c4990581c4ea84389a6feffffff0280d1f0"
        "08000000001976a914ff5e8c6fe7e2dd7918232f05a4db1fe1239bb07d88aca51f1521010000001976a9147050b925878deb"
        "85c4713fc84b0a165dcde4bf8288ac6e000000");
    auto const genesis = domain::chain::block::genesis_regtest();
    domain::chain::block const block{genesis.header(),
        domain::chain::transaction::list{genesis.transactions().front(), spend}};
    block_location const location{5, 1, 1700000000, std::nullopt, std::nullopt};

    // The spend's one input spent 50 BCH, and it pays 1.5 and 48.49999781.
    std::vector<domain::chain::output> const spent{
        domain::chain::output{5'000'000'000u, domain::chain::script{}, domain::chain::token_data_opt{}}};
    auto const fees = transaction_fees(block, spent);
    REQUIRE(fees);
    CHECK(*fees == std::vector<uint64_t>{0, 219});

    // Between the outputs and the hex of the spend, and on no other transaction.
    auto const json = render_block_verbose(block, location, true, regtest, flags, false, *fees);
    auto const at = json.find(R"(}],"fee":0.00000219,"hex":"0200000001)");
    REQUIRE(at != std::string::npos);
    CHECK(json.find(R"("fee":)") == at + 3);
    CHECK(json.find(R"("fee":)", at + 4) == std::string::npos);

    // Without fees, and with txids only, no transaction has the field.
    CHECK_FALSE(contains(render_block_verbose(block, location, true, regtest, flags), R"("fee":)"));
    CHECK_FALSE(contains(render_block_verbose(block, location, false, regtest, flags, false, *fees), R"("fee":)"));
    // A list that is not one fee for each transaction is no list.
    std::vector<uint64_t> const one{0};
    CHECK_FALSE(contains(render_block_verbose(block, location, true, regtest, flags, false, one), R"("fee":)"));
}

TEST_CASE("transaction_fees needs one spent output for each input and no transaction paying more than it spends",
          "[rpc query]") {
    auto const spend = parse_tx(
        "02000000013cd49214320f36fd78fd8ed5daf9c25c95d392fbfd9c5e3d1b2da4fa6f7927f0000000006441a51a5935eb9d2b"
        "2c36aa9d1d1d855ee54fac0a1e8e3ef507a2f52eb4afa28997722a551b5449824e7a9cd30a4630881969ad5cb0612a5a8a16"
        "d8db0451581a2f4121028cffeaef2d58730ff8f558425a0fd37d37db7b7bf0679c4990581c4ea84389a6feffffff0280d1f0"
        "08000000001976a914ff5e8c6fe7e2dd7918232f05a4db1fe1239bb07d88aca51f1521010000001976a9147050b925878deb"
        "85c4713fc84b0a165dcde4bf8288ac6e000000");
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const& coinbase = genesis.transactions().front();
    domain::chain::block const block{genesis.header(), domain::chain::transaction::list{coinbase, spend, spend}};
    auto const worth = [](uint64_t value) {
        return domain::chain::output{value, domain::chain::script{}, domain::chain::token_data_opt{}};
    };

    // Each transaction takes its own inputs' outputs, in block order.
    auto const fees = transaction_fees(block, std::vector{worth(5'000'000'000u), worth(4'999'999'781u)});
    REQUIRE(fees);
    CHECK(*fees == std::vector<uint64_t>{0, 219, 0});

    // An output short, one too many, and an input worth less than the outputs.
    CHECK( ! transaction_fees(block, std::vector{worth(5'000'000'000u)}));
    CHECK( ! transaction_fees(block, std::vector{worth(5'000'000'000u), worth(5'000'000'000u), worth(1)}));
    CHECK( ! transaction_fees(block, std::vector{worth(5'000'000'000u), worth(4'999'999'780u)}));

    // A block of its coinbase alone spends nothing.
    domain::chain::block const alone{genesis.header(), domain::chain::transaction::list{coinbase}};
    auto const none = transaction_fees(alone, {});
    REQUIRE(none);
    CHECK(*none == std::vector<uint64_t>{0});
    CHECK( ! transaction_fees(alone, std::vector{worth(1)}));
}

namespace {

// A pay-to-public-key-hash output: 8 bytes of value, then 26 of script.
domain::chain::output p2pkh(uint64_t value) {
    data_chunk bytes{0x76, 0xa9, 0x14};
    bytes.insert(bytes.end(), 20, 0x11);
    bytes.push_back(0x88);
    bytes.push_back(0xac);
    return domain::chain::output{value, domain::chain::script{std::move(bytes), false},
        domain::chain::token_data_opt{}};
}

// An input with an empty script: 41 bytes.
domain::chain::input spending(uint8_t first, uint32_t index) {
    hash_digest hash{};
    hash.front() = first;
    return domain::chain::input{domain::chain::output_point{hash, index}, domain::chain::script{},
        max_input_sequence};
}

// The coinbase of 96 bytes, then four transactions of known size and fee.
struct stats_block {
    domain::chain::block block;
    std::vector<domain::chain::output> spent;    // what each input spends, in block order
};

stats_block block_for_stats() {
    auto const coinbase = parse_tx(
        "02000000010000000000000000000000000000000000000000000000000000000000000000ffffffff0b016f0101062f"
        "41424c412fffffffff01dbf2052a010000001976a9146cafb31b9a10a61a992bf94af8db42bdb3a23b1488ac00000000");
    // 219 bytes: 50 BCH in, 1.5 and 48.49999781 out.
    auto const spend = parse_tx(
        "02000000013cd49214320f36fd78fd8ed5daf9c25c95d392fbfd9c5e3d1b2da4fa6f7927f0000000006441a51a5935eb9d2b"
        "2c36aa9d1d1d855ee54fac0a1e8e3ef507a2f52eb4afa28997722a551b5449824e7a9cd30a4630881969ad5cb0612a5a8a16"
        "d8db0451581a2f4121028cffeaef2d58730ff8f558425a0fd37d37db7b7bf0679c4990581c4ea84389a6feffffff0280d1f0"
        "08000000001976a914ff5e8c6fe7e2dd7918232f05a4db1fe1239bb07d88aca51f1521010000001976a9147050b925878deb"
        "85c4713fc84b0a165dcde4bf8288ac6e000000");
    // 4 + 1 + 2 * 41 + 1 + 34 + 4 = 126 bytes.
    domain::chain::transaction const two_in{2, 0, domain::chain::input::list{spending(1, 0), spending(1, 1)},
        domain::chain::output::list{p2pkh(10'000)}};
    // 4 + 1 + 41 + 1 + 2 * 34 + 4 = 119 bytes.
    domain::chain::transaction const two_out{2, 0, domain::chain::input::list{spending(2, 0)},
        domain::chain::output::list{p2pkh(3'000), p2pkh(2'000)}};
    // 4 + 1 + 41 + 1 + 34 + 4 = 85 bytes.
    domain::chain::transaction const one_each{2, 0, domain::chain::input::list{spending(3, 0)},
        domain::chain::output::list{p2pkh(700)}};
    REQUIRE(coinbase.serialized_size(true) == 96);
    REQUIRE(spend.serialized_size(true) == 219);
    REQUIRE(two_in.serialized_size(true) == 126);
    REQUIRE(two_out.serialized_size(true) == 119);
    REQUIRE(one_each.serialized_size(true) == 85);

    auto const genesis = domain::chain::block::genesis_regtest();
    // Fees: 219 (1 satoshi per byte), 11,000 - 10,000 = 1,000 (7 per byte,
    // 7.9 rounded down), 5,600 - 5,000 = 600 (5) and 1,000 - 700 = 300 (3).
    // The last input spends a 10-byte output, OP_TRUE; the others 34-byte ones.
    return {domain::chain::block{genesis.header(),
                domain::chain::transaction::list{coinbase, spend, two_in, two_out, one_each}},
        {p2pkh(5'000'000'000u), p2pkh(6'000), p2pkh(5'000), p2pkh(5'600),
         domain::chain::output{1'000, domain::chain::script{data_chunk{0x51}, false},
             domain::chain::token_data_opt{}}}};
}

} // namespace

TEST_CASE("render_block_stats gives each statistic of a block of known fees and sizes", "[rpc query]") {
    auto const [block, spent] = block_for_stats();
    block_stats_location const location{5, 1700000000, 5'000'000'000u};

    // Four transactions after the coinbase: fees 219, 1,000, 600 and 300 (2,119
    // in all), sizes 219, 126, 119 and 85 (549), feerates 1, 7, 5 and 3.
    //   avgfee 2,119 / 4 = 529, avgfeerate 2,119 / 549 = 3, avgtxsize 549 / 4 = 137;
    //   medianfee (300 + 600) / 2 = 450, mediantxsize (119 + 126) / 2 = 122;
    //   by feerate the sizes add up to 219, 304, 423 and 549 bytes, against
    //   percentiles of 54.9, 137.25, 274.5, 411.75 and 494.1: 1, 1, 3, 5, 7;
    //   ins 1 + 2 + 1 + 1 = 5, outs 1 + 2 + 1 + 2 + 1 = 7, the coinbase's included;
    //   total_out 4,999,999,781 + 10,000 + 5,000 + 700, the coinbase's not;
    //   utxo_size_inc 7 * (34 + 41) - 4 * (34 + 41) - (10 + 41) = 174.
    auto const json = render_block_stats(block, location, spent, {});
    REQUIRE(json);
    CHECK(*json == R"({"avgfee":0.00000529,"avgfeerate":0.00000003,"avgtxsize":137,"blockhash":")" +
        encode_hash(block.hash()) + R"(","feerate_percentiles":[0.00000001,0.00000001,0.00000003,0.00000005,)"
        R"(0.00000007],"height":5,"ins":5,"maxfee":0.00001,"maxfeerate":0.00000007,"maxtxsize":219,)"
        R"("medianfee":0.0000045,"mediantime":1700000000,"mediantxsize":122,"minfee":0.00000219,)"
        R"("minfeerate":0.00000001,"mintxsize":85,"outs":7,"subsidy":50,"time":)" +
        std::to_string(block.header().timestamp()) + R"(,"total_out":50.00015481,"total_size":549,)"
        R"("totalfee":0.00002119,"txs":5,"utxo_increase":2,"utxo_size_inc":174})");

    // Only the ones asked for, each once and in name order.
    auto const picked = render_block_stats(block, location, spent,
        std::vector<std::string>{"utxo_size_inc", "height", "avgfee", "height"});
    REQUIRE(picked);
    CHECK(*picked == R"({"avgfee":0.00000529,"height":5,"utxo_size_inc":174})");
}

TEST_CASE("render_block_stats needs the spent outputs only for what is computed from them", "[rpc query]") {
    auto const [block, spent] = block_for_stats();
    block_stats_location const location{5, 1700000000, 5'000'000'000u};

    // What the block holds by itself.
    auto const own = render_block_stats(block, location, std::nullopt,
        std::vector<std::string>{"txs", "ins", "total_out", "mintxsize"});
    REQUIRE(own);
    CHECK(*own == R"({"ins":5,"mintxsize":85,"total_out":50.00015481,"txs":5})");
    // Everything, or any fee, feerate or utxo_size_inc, needs them.
    CHECK( ! render_block_stats(block, location, std::nullopt, {}));
    CHECK( ! render_block_stats(block, location, std::nullopt, std::vector<std::string>{"txs", "medianfee"}));

    // Outputs that do not fit the inputs are no answer: one short, and one
    // worth less than the transaction spending it pays.
    CHECK( ! render_block_stats(block, location, std::span(spent).first(4), {}));
    auto short_of_pay = spent;
    short_of_pay.back() = p2pkh(699);
    CHECK( ! render_block_stats(block, location, short_of_pay, {}));
}

TEST_CASE("getblockstats names: which need the spent outputs, and which are unknown", "[rpc query]") {
    using names = std::vector<std::string>;
    CHECK(block_stats_need_spent(names{}));
    for (auto const* name : {"avgfee", "avgfeerate", "feerate_percentiles", "maxfee", "maxfeerate",
                             "medianfee", "minfee", "minfeerate", "totalfee", "utxo_size_inc"}) {
        CAPTURE(name);
        CHECK(block_stats_need_spent(names{"height", name}));
    }
    names const own{"avgtxsize", "blockhash", "height", "ins", "maxtxsize", "mediantime", "mediantxsize",
                    "mintxsize", "outs", "subsidy", "time", "total_out", "total_size", "txs", "utxo_increase"};
    CHECK_FALSE(block_stats_need_spent(own));
    CHECK_FALSE(block_stats_need_spent(names{"nosuchstat"}));

    // The first unknown name in name order, as the reference reports it.
    CHECK( ! unknown_block_stat(names{}));
    CHECK( ! unknown_block_stat(own));
    CHECK(unknown_block_stat(names{"txs", "zzz", "fee", "height"}) == std::optional<std::string>{"fee"});
    CHECK(unknown_block_stat(names{"height", ""}) == std::optional<std::string>{""});
}

TEST_CASE("render_transaction decodes token data and an OP_RETURN output", "[rpc query]") {
    // A mutable NFT with commitment aabb and 1000 fungible tokens of category
    // 0102...20 (as stored), then OP_RETURN "test".
    auto const tx = parse_tx(
        "020000000122222222222222222222222222222222222222222222222222222222222222220000000000ffffffff02e80300"
        "000000000041ef0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f207102aabbfde80376a91411"
        "1111111111111111111111111111111111111188ac0000000000000000066a047465737400000000");
    auto const json = render_transaction(tx, regtest, flags);
    CHECK(json.starts_with(
        R"({"txid":"a2a8793850e0e4d606e57e73524d958d60b414c4fe93719f50d509b013a77d61",)"));
    CHECK(contains(json, R"("size":140,)"));
    // The scriptPubKey hex leaves the token prefix out.
    CHECK(contains(json,
        R"("hex":"76a914111111111111111111111111111111111111111188ac","reqSigs":1,"type":"pubkeyhash",)"
        R"("addresses":["bchreg:qqg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zy8lyg7mcr"]},)"
        R"("tokenData":{"category":"201f1e1d1c1b1a191817161514131211100f0e0d0c0b0a090807060504030201",)"
        R"("amount":"1000","nft":{"capability":"mutable","commitment":"aabb"}}})"));
    // Unspendable: no reqSigs and no addresses.
    CHECK(contains(json, R"("value":0,"n":1,)"));
    CHECK(contains(json, R"("hex":"6a0474657374","type":"nulldata"}})"));
}

TEST_CASE("render_transaction lists each key of a bare multisig output", "[rpc query]") {
    auto const tx = parse_tx(
        "020000000133333333333333333333333333333333333333333333333333333333333333330100000000ffffffff01c40900"
        "0000000000475121028cffeaef2d58730ff8f558425a0fd37d37db7b7bf0679c4990581c4ea84389a62103dcfd9e580de35d"
        "8c2060d76dbf9e5561fe20febd2e64380e860a4d59f15ac86452ae00000000");
    auto const json = render_transaction(tx, regtest, flags);
    CHECK(contains(json, R"("reqSigs":1,"type":"multisig","addresses":[)"
        R"("bchreg:qpk2lvcmngg2vx5e90u547xmg27m8g3mzsj5p6rqer","bchreg:qr06s0d0ruqjds4r6aspsymzu3rhzzwh3gvt9sq7as"])"));
    // The same transaction on mainnet: the network's own prefix.
    CHECK(contains(render_transaction(tx, domain::config::network::mainnet, flags), R"("bitcoincash:)"));
}

TEST_CASE("decimal amount formatting preserves exact units", "[rpc query]") {
    CHECK(satoshi_to_bitcoin(0) == "0");
    CHECK(satoshi_to_bitcoin(1) == "0.00000001");
    CHECK(satoshi_to_bitcoin(10) == "0.0000001");
    CHECK(satoshi_to_bitcoin(100000000) == "1");
    CHECK(satoshi_to_bitcoin(150000000) == "1.5");
    CHECK(satoshi_to_bitcoin(5000000219) == "50.00000219");
    CHECK(satoshi_to_bitcoin(2100000000000000) == "21000000");
    CHECK(satoshi_to_bitcoin(max_uint64) == "184467440737.09551615");
    CHECK(encode_base10(max_uint64, 0) == "18446744073709551615");
    CHECK(encode_base10(1000, 0) == "1000");
    CHECK(encode_base10(101, 2) == "1.01");
    CHECK(encode_base10(1, 255) == "0." + std::string(254, '0') + "1");
}

TEST_CASE("render_network_hash_ps divides the work by the time spanned", "[rpc query]") {
    REQUIRE(std::stod(render_network_hash_ps(uint256_t{100}, uint256_t{1300}, 1000u, 1600u)) == 2.0);
    // No time spanned, or a window given backwards: 0.
    REQUIRE(std::stod(render_network_hash_ps(uint256_t{100}, uint256_t{1300}, 1000u, 1000u)) == 0.0);
    REQUIRE(std::stod(render_network_hash_ps(uint256_t{1300}, uint256_t{100}, 1000u, 1600u)) == 0.0);
}

TEST_CASE("chain_name gives each network's short chain name", "[rpc query]") {
    using domain::config::network;
    static_assert(domain::config::chain_name(network::mainnet) == "main");
    static_assert(domain::config::chain_name(network::regtest) == "regtest");
    REQUIRE(domain::config::chain_name(network::mainnet) == "main");
    REQUIRE(domain::config::chain_name(network::testnet) == "test");
    REQUIRE(domain::config::chain_name(network::testnet4) == "test4");
    REQUIRE(domain::config::chain_name(network::scalenet) == "scale");
    REQUIRE(domain::config::chain_name(network::chipnet) == "chip");
    REQUIRE(domain::config::chain_name(network::tempnet) == "temp");
    REQUIRE(domain::config::chain_name(network::regtest) == "regtest");
}

TEST_CASE("chain_name display variant preserves log names", "[rpc query]") {
    using domain::config::network;
    using domain::config::chain_name;
    using domain::config::chain_name_format;
    static_assert(chain_name(network::mainnet) == "main");
    static_assert(chain_name(network::mainnet, chain_name_format::display) == "Mainnet");
    REQUIRE(chain_name(network::mainnet, chain_name_format::display) == "Mainnet");
    REQUIRE(chain_name(network::testnet, chain_name_format::display) == "Testnet");
    REQUIRE(chain_name(network::regtest, chain_name_format::display) == "Regtest");
#if defined(KTH_CURRENCY_BCH)
    REQUIRE(chain_name(network::testnet4, chain_name_format::display) == "Testnet4");
    REQUIRE(chain_name(network::scalenet, chain_name_format::display) == "Scalenet");
    REQUIRE(chain_name(network::chipnet, chain_name_format::display) == "Chipnet");
    REQUIRE(chain_name(network::tempnet, chain_name_format::display) == "Tempnet");
#endif
}

TEST_CASE("render_chain_tips serializes the getchaintips entries", "[rpc query]") {
    REQUIRE(render_chain_tips({}) == "[]");
    REQUIRE(render_chain_tips({{7u, null_hash, 2u, blockchain::header_index::tip_status::headers_only, 4200}, {5u, null_hash, 0u, blockchain::header_index::tip_status::active, 3000}}) ==
        std::string(R"([{"height":7,)"
#if defined(KTH_CURRENCY_BCH)
        R"("ticks":4200,)"
#endif
        R"("hash":")") + zeros + R"(","branchlen":2,"status":"headers-only"},)" +
        R"({"height":5,)"
#if defined(KTH_CURRENCY_BCH)
        R"("ticks":3000,)"
#endif
        R"("hash":")" + zeros + R"(","branchlen":0,"status":"active"}])");
}

TEST_CASE("render_tx_out serializes the gettxout fields", "[rpc query]") {
    // The token output of the transaction decoded above.
    auto const tx = parse_tx(
        "020000000122222222222222222222222222222222222222222222222222222222222222220000000000ffffffff02e80300"
        "000000000041ef0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f207102aabbfde80376a91411"
        "1111111111111111111111111111111111111188ac0000000000000000066a047465737400000000");
    auto const json = render_tx_out(null_hash, 3, tx.outputs().front(), /*coinbase*/ false, regtest, flags);
    CHECK(json.starts_with(std::string(R"({"bestblock":")") + zeros +
        R"(","confirmations":3,"value":0.00001,"scriptPubKey":{"asm":")"));
    CHECK(json.ends_with(
        R"("hex":"76a914111111111111111111111111111111111111111188ac","reqSigs":1,"type":"pubkeyhash",)"
        R"("addresses":["bchreg:qqg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zy8lyg7mcr"]},)"
        R"("tokenData":{"category":"201f1e1d1c1b1a191817161514131211100f0e0d0c0b0a090807060504030201",)"
        R"("amount":"1000","nft":{"capability":"mutable","commitment":"aabb"}},"coinbase":false})"));
}

TEST_CASE("render_network_info serializes the getnetworkinfo fields", "[rpc query]") {
    // NETWORK, BITCOIN_CASH and NETWORK_LIMITED, plus bit 30, which has no name.
    auto const services = uint64_t((1u << 0) | (1u << 5) | (1u << 10) | (1u << 30));
    auto const json = render_network_info({
        .version = "1.5.2",
        .subversion = "/Knuth:1.5.2(EB32.0)/",
        .protocol_version = 70016u,
        .services = services,
        .relay = true,
        .connections = 8u,
        .active = true,
        .byte_fee_satoshis = 0.1f});
    auto const fee = json.find(R"("relayfee":)");
    REQUIRE(fee != std::string::npos);
    REQUIRE(json.substr(0, fee) ==
        R"({"version":1050200,"subversion":"/Knuth:1.5.2(EB32.0)/","protocolversion":70016,)"
        R"("localservices":"0000000040000421",)"
        R"("localservicesnames":["NETWORK","BITCOIN_CASH","NETWORK_LIMITED","UNKNOWN[2^30]"],)"
        R"("localrelay":true,"networkactive":true,"connections":8,)");
    // 0.1 satoshi per byte is 100 satoshis per kB.
    REQUIRE(std::stod(json.substr(fee + 11)) == 0.000001);
    REQUIRE(json.ends_with(R"(,"warnings":""})"));
}

TEST_CASE("render_network_info reads the version number part by part", "[rpc query]") {
    auto const version = [](std::string_view text) {
        auto const json = render_network_info({.version = text, .subversion = "", .protocol_version = 0u,
            .services = 0u, .relay = false, .connections = 0u, .byte_fee_satoshis = 0.0f});
        return json.substr(0, json.find(','));
    };
    REQUIRE(version("1.5.2") == R"({"version":1050200)");
    REQUIRE(version("12.0.7") == R"({"version":12000700)");
    REQUIRE(version("2.1") == R"({"version":2010000)");
    REQUIRE(version("1.5.2-rc1") == R"({"version":1050200)");
    REQUIRE(version("unknown") == R"({"version":0)");
}

TEST_CASE("render_raw_mempool_verbose keys each entry by its txid", "[rpc query]") {
    REQUIRE(render_raw_mempool_verbose({}) == "{}");
    REQUIRE(render_raw_mempool_verbose({{null_hash, /*fee*/ 219u, /*size*/ 219u, /*time*/ 42u, {}, {null_hash}}}) ==
        std::string(R"({")") + zeros + R"(":{"fees":{"base":0.00000219,"modified":0.00000219},)" +
        R"("size":219,"time":42,"depends":[],"spentby":[")" + zeros + R"("]}})");
}
#if defined(KTH_CURRENCY_BCH)
#if __has_include(<kth/node/rpc/chain_progress.hpp>)
#include <kth/node/rpc/chain_progress.hpp>
#endif
TEST_CASE("blockchain RPC exposes tick height and both boundary intervals", "[rpc query][faster_blocks]") {
    auto const text = render_blockchain_info({
        .chain = "chip", .blocks = 100, .headers = 100,
        .best_block_hash = null_hash, .difficulty = 1.0,
        .median_time = 0, .chain_work = std::nullopt, .size_on_disk = 0,
        .initial_block_download = false, .progress = chain_progress{60000, 600, 60}});
    CHECK(text.find("\"ticks\":60000") != std::string::npos);
    CHECK(text.find("\"target_time\":600") != std::string::npos);
    CHECK(text.find("\"next_target_time\":60") != std::string::npos);
}
#endif

#if defined(KTH_CURRENCY_BCH)
TEST_CASE("header RPC distinguishes the boundary block from its successor", "[rpc query][faster_blocks]") {
    domain::chain::header const header{4, null_hash, null_hash, 1000, 0x1d00ffff, 0};
    auto const before = render_block_header(header, 100, null_hash, 1, chain_progress{60000, 600, 60});
    CHECK(before.find("\"ticks\":60000") != std::string::npos);
    CHECK(before.find("\"target_time\":600") != std::string::npos);
    CHECK(before.find("\"next_target_time\":60") != std::string::npos);
    auto const after = render_block_header(header, 101, null_hash, 1, chain_progress{60060, 60, 60});
    CHECK(after.find("\"ticks\":60060") != std::string::npos);
}
#endif

#if defined(KTH_CURRENCY_BCH)
namespace {
template <typename Location>
void tick_depth_for_verbose_location(Location& location, int64_t depth) {
    // Preserve the same serializer observation on the unchanged API, which
    // cannot accept tick depth yet: the expected JSON fields still fail there.
    if constexpr (requires { location.confirmations_ticks = depth; }) {
        location.confirmations_ticks = depth;
    }
}
template <typename Location>
void own_tick_for_verbose_block(Location& location, chain_progress const& progress) {
    if constexpr (requires { location.progress = progress; }) {
        location.progress = progress;
    }
}
}
TEST_CASE("verbose transaction tick depth preserves omission and stale conventions", "[rpc query][rpc verbose ticks]") {
    domain::chain::transaction tx{2u, 0u, {}, {}};
    transaction_location location{null_hash, 3, 1700000000};
    tick_depth_for_verbose_location(location, 720);
    auto const active = render_transaction_verbose(tx, regtest, flags, location);
    CHECK(contains(active, R"("confirmations":3,"confirmations_ticks":720,)"));
    location.confirmations = -1;
    tick_depth_for_verbose_location(location, -1);
    auto const stale = render_transaction_verbose(tx, regtest, flags, location);
    CHECK(contains(stale, R"("confirmations":0,"confirmations_ticks":0,"in_active_chain":false})"));
    CHECK_FALSE(contains(stale, R"("blocktime":)"));
    auto const mempool = render_transaction_verbose(tx, regtest, flags, std::nullopt);
    CHECK_FALSE(contains(mempool, R"("confirmations":)"));
    CHECK_FALSE(contains(mempool, R"("confirmations_ticks":)"));
}
TEST_CASE("verbose stale block retains its own ticks and negative depth sentinel", "[rpc query][rpc verbose ticks]") {
    auto const block = domain::chain::block::genesis_regtest();
    block_location location{12, -1, 1700000000, std::nullopt, std::nullopt};
    tick_depth_for_verbose_location(location, -1);
    own_tick_for_verbose_block(location, chain_progress{7200, 600, 60});
    for (auto const verbosity_two : {false, true}) {
        auto const json = render_block_verbose(block, location, verbosity_two, regtest, flags);
        CHECK(contains(json, R"("confirmations":-1,"confirmations_ticks":-1,)"));
        CHECK(contains(json, R"("height":12,"ticks":7200,"target_time":600,"next_target_time":60,)"));
    }
}
#endif
