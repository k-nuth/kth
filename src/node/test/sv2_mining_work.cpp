// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <algorithm>
#include <cctype>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <kth/domain/chain/block.hpp>
#include <kth/domain/chain/compact.hpp>
#include <kth/domain/chain/token_data.hpp>
#include <kth/domain/message/transaction.hpp>
#include <kth/domain/wallet/cashaddr.hpp>
#include <kth/domain/wallet/payment_address.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/mining/work.hpp>

using namespace kth;
using namespace kth::node::mining;

namespace {

hash_digest maximum_target() {
    hash_digest target;
    target.fill(0xff);
    return target;
}

open_request request(uint32_t id = 0, channel_kind kind = channel_kind::standard) {
    open_request value;
    value.request_id = id;
    value.kind = kind;
    value.max_target = maximum_target();
    return value;
}

blockchain::mining_template mining_template() {
    blockchain::mining_template value{};
    value.version = 0x20000000u;
    value.height = 1;
    value.bits = 0x207fffffu;
    value.min_time = 100;
    value.current_time = 101;
    value.coinbase_value = 5000000000;
    value.size_limit = 32000000;
    value.sigchecks_limit = 640000;
    return value;
}

domain::chain::output::list outputs(uint64_t value) {
    short_hash hash{};
    hash.fill(0x42);
    return {{value, domain::chain::script(
        domain::chain::script::to_pay_public_key_hash_pattern(hash)), std::nullopt}};
}

domain::chain::transaction coinbase(work_job const& job, opened_channel const& channel,
    data_chunk const& extranonce = {}) {
    auto raw = job.coinbase_tx_prefix;
    raw.insert(raw.end(), channel.extranonce_prefix.begin(), channel.extranonce_prefix.end());
    raw.insert(raw.end(), extranonce.begin(), extranonce.end());
    raw.insert(raw.end(), job.coinbase_tx_suffix.begin(), job.coinbase_tx_suffix.end());
    byte_reader source(raw);
    auto const tx = domain::chain::transaction::from_data(source, true);
    REQUIRE(tx.has_value());
    REQUIRE(source.is_exhausted());
    return *tx;
}

share_request share(work_job const& job, uint32_t nonce = 0) {
    share_request value;
    value.extended = job.extended;
    value.channel_id = job.channel_id;
    value.job_id = job.job_id;
    value.nonce = nonce;
    value.ntime = job.ntime_start;
    value.version = job.version;
    return value;
}

void require_share_error(work_engine& engine, share_request const& value, std::string_view error) {
    auto const result = engine.submit(value);
    REQUIRE(result.status == share_status::rejected);
    REQUIRE(result.error_code == error);
    REQUIRE(result.channel_id == value.channel_id);
    REQUIRE(result.sequence_number == value.sequence_number);
    REQUIRE_FALSE(result.block);
}

void require_accepted(share_outcome const& result) {
    REQUIRE(result.status != share_status::rejected);
    REQUIRE(result.error_code.empty());
    REQUIRE(result.accepted_count == 1);
}

#if defined(KTH_CURRENCY_BCH)
std::string cash_address(uint8_t version, data_chunk const& hash,
    std::string_view prefix = "bchreg") {
    data_chunk bytes{version};
    bytes.insert(bytes.end(), hash.begin(), hash.end());
    data_chunk payload;
    uint32_t accumulator = 0;
    unsigned bits = 0;
    for (auto byte : bytes) {
        accumulator = (accumulator << 8) | byte;
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            payload.push_back(static_cast<uint8_t>((accumulator >> bits) & 31));
        }
    }
    if (bits != 0) payload.push_back(static_cast<uint8_t>((accumulator << (5 - bits)) & 31));
    return domain::wallet::cashaddr::encode(prefix, payload);
}
#endif

} // namespace

TEST_CASE("Mining payout is a supported cashaddr for the selected network", "[sv2 mining]") {
    std::string error;
#if defined(KTH_CURRENCY_BCH)
    short_hash hash{};
    hash.fill(0x42);
    data_chunk const hash20(hash.begin(), hash.end());
    for (auto const version : {0u, 8u, 16u, 24u}) {
        auto const value = payout_from_address(cash_address(version, hash20),
            domain::config::network::regtest, error);
        INFO(error);
        REQUIRE(value.has_value());
        auto const expected = domain::chain::script((version & 8) != 0
            ? domain::chain::script::to_pay_script_hash_pattern(hash)
            : domain::chain::script::to_pay_public_key_hash_pattern(hash));
        REQUIRE(value->script == expected);
        REQUIRE(error.empty());
    }
    hash_digest hash32{};
    hash32.fill(0x24);
    data_chunk const long_hash(hash32.begin(), hash32.end());
    for (auto const version : {11u, 27u}) {
        auto const value = payout_from_address(cash_address(version, long_hash),
            domain::config::network::regtest, error);
        REQUIRE(value.has_value());
        REQUIRE(value->script == domain::chain::script(
            domain::chain::script::to_pay_script_hash_32_pattern(hash32)));
    }
    auto uppercase = cash_address(0, hash20);
    std::transform(uppercase.begin(), uppercase.end(), uppercase.begin(),
        [](unsigned char value) { return static_cast<char>(std::toupper(value)); });
    REQUIRE(payout_from_address(uppercase, domain::config::network::regtest, error));
    REQUIRE(payout_from_address(cash_address(0, hash20, "bitcoincash"),
        domain::config::network::mainnet, error));
    REQUIRE(payout_from_address(cash_address(0, hash20, "bchtest"),
        domain::config::network::chipnet, error));
    auto valid = cash_address(0, hash20);
    auto malformed = valid;
    malformed.back() = malformed.back() == 'q' ? 'p' : 'q';
    auto const legacy = domain::wallet::payment_address::from_shorthash(hash, domain::wallet::payment_address::testnet_p2kh).value();
    for (auto const& refused : {std::string{}, std::string("bchreg:q"), malformed,
            valid.substr(valid.find(':') + 1), legacy.encoded_legacy(),
            cash_address(0, hash20, "bchtest"), cash_address(0, hash20, "bitcoincash"),
            cash_address(3, long_hash), cash_address(32, hash20), cash_address(128, hash20),
            cash_address(4, data_chunk(40, 0x42))}) {
        INFO(refused);
        REQUIRE_FALSE(payout_from_address(refused, domain::config::network::regtest, error));
        REQUIRE_FALSE(error.empty());
    }
    auto [prefix, payload] = domain::wallet::cashaddr::decode(valid, "bchreg");
    payload.back() |= 1;
    REQUIRE_FALSE(payout_from_address(domain::wallet::cashaddr::encode(prefix, payload),
        domain::config::network::regtest, error));
    node::sv2_settings settings;
    REQUIRE(mining_startup_reason(settings, domain::config::network::regtest).empty());
    settings.mining.enabled = true;
    REQUIRE_FALSE(mining_startup_reason(settings, domain::config::network::regtest).empty());
    settings.enabled = true;
    REQUIRE_FALSE(mining_startup_reason(settings, domain::config::network::regtest).empty());
    settings.mining.address = "invalid";
    REQUIRE_FALSE(mining_startup_reason(settings, domain::config::network::regtest).empty());
    settings.mining.address = valid;
    REQUIRE(mining_startup_reason(settings, domain::config::network::regtest).empty());
    settings.mining.open_channel_timeout_seconds = 0;
    REQUIRE_FALSE(mining_startup_reason(settings, domain::config::network::regtest).empty());
#else
    REQUIRE_FALSE(payout_from_address("bitcoincash:q", domain::config::network::mainnet, error));
    REQUIRE_FALSE(error.empty());
#endif
}

TEST_CASE("Mining channels have disjoint extranonces and bounded opens", "[sv2 mining]") {
    work_engine engine(1);
    auto const standard = engine.open(request(1));
    auto extended_request = request(2, channel_kind::extended);
    extended_request.min_extranonce_size = 32;
    auto const extended = engine.open(extended_request);
    REQUIRE(standard.status == open_status::opened);
    REQUIRE(extended.status == open_status::opened);
    REQUIRE(standard.channel_id != extended.channel_id);
    REQUIRE(standard.group_channel_id != standard.channel_id);
    REQUIRE(standard.group_channel_id != extended.channel_id);
    REQUIRE(standard.extranonce_prefix.size() == extranonce_prefix_size);
    REQUIRE(standard.extranonce_prefix != extended.extranonce_prefix);
    REQUIRE(extended.extranonce_size == 32);
    REQUIRE(engine.channel_count() == 2);
    work_engine other(uint64_t{1} << 32 | 1);
    REQUIRE(other.open(request()).extranonce_prefix != standard.extranonce_prefix);
    REQUIRE(engine.open(request(1)).error_code == error_duplicate_request_id);
    auto unsupported = request(3, channel_kind::extended);
    unsupported.standard_only = true;
    REQUIRE(engine.open(unsupported).error_code == error_requires_standard_jobs);
    unsupported.request_id = 4;
    unsupported.standard_only = false;
    unsupported.min_extranonce_size = 33;
    REQUIRE(engine.open(unsupported).error_code == error_extranonce_too_large);
    for (uint32_t id = 5; engine.channel_count() < max_mining_channels; ++id) {
        REQUIRE(engine.open(request(id)).status == open_status::opened);
    }
    REQUIRE(engine.open(request(100)).error_code == error_too_many_channels);
    REQUIRE(engine.close(standard.channel_id));
    REQUIRE_FALSE(engine.close(standard.channel_id));
    REQUIRE(engine.close(extended.group_channel_id));
    REQUIRE(engine.open(request(101)).status == open_status::opened);

    work_engine requests(0);
    for (uint32_t id = 0; id < max_remembered_requests; ++id) {
        auto const opened = requests.open(request(id));
        REQUIRE(opened.status == open_status::opened);
        REQUIRE(requests.close(opened.channel_id));
    }
    REQUIRE(requests.open(request(max_remembered_requests)).status == open_status::protocol_error);
}

TEST_CASE("Mining targets track nominal hashes at all finite scales", "[sv2 mining]") {
    work_engine engine(0);
    auto value = request();
    REQUIRE(engine.open(value).target == maximum_target());
    for (auto const rate : {1.f, 1000000.f, 1000000000000000.f}) {
        ++value.request_id;
        value.nominal_hash_rate = rate;
        auto const opened = engine.open(value);
        REQUIRE(opened.status == open_status::opened);
        uint256_t const hashes = static_cast<uint64_t>(rate) * uint256_t{share_interval_seconds};
        REQUIRE(to_uint256(opened.target) == std::numeric_limits<uint256_t>::max() / hashes);
    }
    ++value.request_id;
    value.nominal_hash_rate = std::numeric_limits<float>::denorm_min();
    REQUIRE(engine.open(value).target == maximum_target());
    ++value.request_id;
    value.nominal_hash_rate = std::numeric_limits<float>::max();
    auto const huge = to_uint256(engine.open(value).target);
    REQUIRE(huge > 0);
    REQUIRE(huge < (uint256_t{1} << 128));
    ++value.request_id;
    value.nominal_hash_rate = 1;
    value.max_target = {};
    value.max_target[0] = 42;
    REQUIRE(engine.open(value).target == value.max_target);
    for (auto const invalid : {-0.f, -1.f, std::numeric_limits<float>::infinity(),
            std::numeric_limits<float>::quiet_NaN()}) {
        ++value.request_id;
        value.nominal_hash_rate = invalid;
        REQUIRE(engine.open(value).status == open_status::protocol_error);
        REQUIRE(engine.update(1, invalid, maximum_target()).protocol_error);
    }
    REQUIRE(engine.update(0, 1, maximum_target()).unknown);
}

TEST_CASE("Mining coinbase carries the configured tag right after the height", "[sv2 mining]") {
    std::string_view const text = "/CyberAshven Knuth/";
    data_chunk const tag(text.begin(), text.end());
    work_engine engine(0x1234, {}, tag);
    auto const channel = engine.open(request(1, channel_kind::extended));
    auto const tmpl = mining_template();
    auto const jobs = engine.on_template(tmpl, outputs(tmpl.coinbase_value));
    REQUIRE(jobs.size() == 1);
    data_chunk const extra(channel.extranonce_size, 0x24);
    auto const tx = coinbase(jobs.front(), channel, extra);
    auto const& script = tx.inputs().front().script().bytes();
    REQUIRE(script.size() <= coinbase_script_limit);
    REQUIRE(tx.serialized_size(true) >= 100);
    // One BIP34 byte for height 1, then the tag as one data push (its length,
    // then its bytes), then the four generation bytes.
    REQUIRE(script.front() == 0x51);
    REQUIRE(script.size() >= 6 + tag.size());
    REQUIRE(script[1] == tag.size());
    REQUIRE(std::equal(tag.begin(), tag.end(), script.begin() + 2));
    auto const raw = to_data_chunk(tx, true);
    auto const& prefix = jobs.front().coinbase_tx_prefix;
    REQUIRE(std::equal(channel.extranonce_prefix.begin(), channel.extranonce_prefix.end(),
        raw.begin() + static_cast<std::ptrdiff_t>(prefix.size())));

    // The bytes a payout request commits to carry the same tag at the same place.
    auto const payout_prefix = payout_coinbase_prefix(1, 7, 12, 8, tag);
    REQUIRE(payout_prefix);
    REQUIRE(payout_prefix->size() >= 6 + tag.size());
    REQUIRE(payout_prefix->front() == 0x51);
    // One data push after the height: its length, then the tag.
    REQUIRE((*payout_prefix)[1] == tag.size());
    REQUIRE(std::equal(tag.begin(), tag.end(), payout_prefix->begin() + 2));
    REQUIRE(payout_coinbase_prefix(1, 7, 12, 8) != payout_prefix);

    // A tag one byte past what one push opcode holds builds no work.
    data_chunk const long_tag(max_coinbase_tag_push_size + 1, 'x');
    REQUIRE_FALSE(payout_coinbase_prefix(1, 7, 4, 8, long_tag));
    work_engine refused(0x1234, {}, long_tag);
    (void)refused.open(request(1, channel_kind::extended));
    REQUIRE(refused.on_template(tmpl, outputs(tmpl.coinbase_value)).empty());
    REQUIRE(payout_coinbase_prefix(1, 7, 4, 8, data_chunk(max_coinbase_tag_push_size, 'x')));
    // A pool's 64-byte share-chain tag fits beside a 20-byte extranonce; the
    // scriptSig limit still refuses it beside 32 bytes.
    data_chunk const pool_tag(64, 'x');
    REQUIRE(payout_coinbase_prefix(1, 7, 12, 8, pool_tag));
    REQUIRE_FALSE(payout_coinbase_prefix(1, 7, 16, 16, pool_tag));
    // sv2.coinbase_tag keeps its own limit: a longer one is cut to it, and the
    // node starts.
    data_chunk const longest(max_coinbase_tag_size, 'x');
    REQUIRE(payout_coinbase_prefix(1, 7, 12, 8, longest));
    node::sv2_settings settings;
    settings.coinbase_tag = std::string(max_coinbase_tag_size + 1, 'x');
    REQUIRE(mining_startup_reason(settings, domain::config::network::regtest).empty());
    REQUIRE(coinbase_tag_bytes(settings.coinbase_tag) == longest);
    REQUIRE(payout_coinbase_prefix(1, 7, 12, 8, coinbase_tag_bytes(settings.coinbase_tag)));
}

TEST_CASE("Mining cuts sv2.coinbase_tag to fit and never refuses it", "[sv2 mining]") {
    auto const as_text = [](data_chunk const& bytes) {
        return std::string(bytes.begin(), bytes.end());
    };

    SECTION("a tag that fits is written as configured, without the spaces at its ends") {
        REQUIRE(as_text(coinbase_tag_bytes("  My Pool  ")) == "My Pool");
        REQUIRE(coinbase_tag_warning("  My Pool  ").empty());
        REQUIRE(coinbase_tag_bytes("").empty());
        REQUIRE(coinbase_tag_bytes("   ").empty());
        REQUIRE(coinbase_tag_warning("").empty());
        std::string const longest(max_coinbase_tag_size, 'x');
        REQUIRE(as_text(coinbase_tag_bytes(longest)) == longest);
        REQUIRE(coinbase_tag_warning(longest).empty());
    }

    SECTION("a longer tag is cut without the space the cut leaves") {
        std::string const text = std::string(max_coinbase_tag_size - 1, 'x') + " yz";
        REQUIRE(as_text(coinbase_tag_bytes(text)) == std::string(max_coinbase_tag_size - 1, 'x'));
        auto const warning = coinbase_tag_warning(text);
        REQUIRE(warning.find("is 42 bytes, more than the 40") != std::string::npos);
    }

    SECTION("a cut never splits a UTF-8 character") {
        // U+00E9 is two bytes, C3 A9; the 40th byte would be its first.
        std::string const text = std::string(max_coinbase_tag_size - 1, 'x') + "\xc3\xa9";
        REQUIRE(as_text(coinbase_tag_bytes(text)) == std::string(max_coinbase_tag_size - 1, 'x'));
        REQUIRE_FALSE(coinbase_tag_warning(text).empty());
        // Ending exactly on the limit, it stays whole.
        std::string const fits = std::string(max_coinbase_tag_size - 2, 'x') + "\xc3\xa9";
        REQUIRE(as_text(coinbase_tag_bytes(fits)) == fits);
    }

    SECTION("a long tag never stops the node") {
        node::sv2_settings settings;
        settings.coinbase_tag = std::string(3 * max_coinbase_tag_size, 'x');
        REQUIRE(mining_startup_reason(settings, domain::config::network::regtest).empty());
        REQUIRE(coinbase_tag_bytes(settings.coinbase_tag).size() == max_coinbase_tag_size);
    }
}

TEST_CASE("Mining coinbase preserves the supplied payout split and merkle path", "[sv2 mining]") {
    work_engine engine(0x1234);
    auto const standard = engine.open(request(1));
    auto const extended = engine.open(request(2, channel_kind::extended));
    auto tmpl = mining_template();
    for (uint32_t id = 1; id <= 3; ++id) {
        auto selected_outputs = outputs(1);
        selected_outputs.front().set_token_data(domain::chain::make_fungible(null_hash, id));
        tmpl.selection.txs.push_back(std::make_shared<domain::message::transaction>(
            domain::chain::transaction{1, id, {}, std::move(selected_outputs)}));
    }
    auto split = outputs(tmpl.coinbase_value - 1);
    auto second = outputs(1);
    split.insert(split.end(), second.begin(), second.end());
    split.push_back({0, domain::chain::script(domain::chain::script::to_null_data_pattern(
        data_chunk{0x42})), std::nullopt});
    auto const jobs = engine.on_template(tmpl, split);
    REQUIRE(jobs.size() == 2);
    REQUIRE(engine.has_active_job());
    for (size_t i = 0; i < jobs.size(); ++i) {
        auto const& channel = i == 0 ? standard : extended;
        data_chunk const extra(channel.extranonce_size, 0x24);
        auto const tx = coinbase(jobs[i], channel, extra);
        REQUIRE(tx.outputs() == split);
        REQUIRE(tx.inputs().size() == 1);
        REQUIRE(tx.inputs().front().previous_output().is_null());
        REQUIRE(tx.inputs().front().sequence() == 0xffffffffu);
        REQUIRE(tx.serialized_size(true) >= 100);
        REQUIRE(tx.inputs().front().script().bytes().size() <= coinbase_script_limit);
        REQUIRE(tx.inputs().front().script().bytes().front() == 0x51);
        auto root = tx.hash();
        for (auto const& sibling : jobs[i].merkle_path) root = bitcoin_hash(build_chunk({root, sibling}));
        auto const block = assemble_block(domain::chain::header{}, tx, tmpl.selection.txs);
        REQUIRE(root == block.generate_merkle_root());
        if (i == 0) REQUIRE(root == jobs[i].merkle_root);
        auto const& prefix = jobs[i].coinbase_tx_prefix;
        auto const raw = to_data_chunk(tx, true);
        REQUIRE(raw[4] == 1);
        REQUIRE(std::equal(channel.extranonce_prefix.begin(), channel.extranonce_prefix.end(),
            raw.begin() + static_cast<std::ptrdiff_t>(prefix.size())));
        REQUIRE(std::equal(extra.begin(), extra.end(), raw.begin()
            + static_cast<std::ptrdiff_t>(prefix.size() + channel.extranonce_prefix.size())));
    }
}

TEST_CASE("Mining rejects malformed templates and coinbases before advertising work", "[sv2 mining]") {
    work_engine engine(0);
    auto const opened = engine.open(request());
    auto tmpl = mining_template();
    auto paid = outputs(tmpl.coinbase_value);
    REQUIRE_FALSE(engine.on_channel(0, tmpl, paid));
    SECTION("overflow target") { tmpl.bits = 0x23010000; }
    SECTION("zero target") { tmpl.bits = 0; }
    SECTION("time before MTP") { tmpl.current_time = tmpl.min_time - 1; }
    SECTION("coinbase does not fit") { tmpl.size_limit = 99; }
    SECTION("selection does not fit") { tmpl.selection.total_size = tmpl.size_limit; }
    SECTION("block header and transaction count do not fit") { tmpl.size_limit = 180; }
    SECTION("wrong payout total") { paid.front().set_value(tmpl.coinbase_value - 1); }
    SECTION("coinbase cannot mint CashTokens") {
        paid.front().set_token_data(domain::chain::make_fungible(null_hash, 1));
    }
    SECTION("overflow payout total") {
        paid = outputs(std::numeric_limits<uint64_t>::max());
        paid.push_back(outputs(1).front());
    }
    SECTION("no outputs") { tmpl.coinbase_value = 0; paid.clear(); }
    SECTION("too many outputs") { tmpl.coinbase_value = 0; paid.assign(257, outputs(0).front()); }
    SECTION("output bytes bound") {
        paid.front().set_script(domain::chain::script(data_chunk(65536, 0), false));
    }
    SECTION("suffix field bound") {
        paid.front().set_script(domain::chain::script(data_chunk(65516, 0), false));
    }
    SECTION("height range") { tmpl.height = std::numeric_limits<size_t>::max(); }
    SECTION("height push field bound") { tmpl.height = uint64_t{1} << 55; }
    REQUIRE_FALSE(engine.on_channel(opened.channel_id, tmpl, paid));
    REQUIRE_FALSE(engine.has_active_job());
}

TEST_CASE("Mining replacement jobs give fresh hash space and only a new tip invalidates old work, even on failure", "[sv2 mining]") {
    for (auto const kind : {channel_kind::standard, channel_kind::extended}) {
        work_engine engine(0);
        auto const opened = engine.open(request(0, kind));
        auto tmpl = mining_template();
        auto const paid = outputs(tmpl.coinbase_value);
        auto const first = engine.on_channel(opened.channel_id, tmpl, paid);
        REQUIRE(first.has_value());
        auto value = share(*first);
        value.extranonce.resize(opened.extranonce_size, 0x42);
        require_accepted(engine.submit(value));
        auto const next = engine.on_channel(opened.channel_id, tmpl, paid);
        REQUIRE(next.has_value());
        REQUIRE(next->coinbase_tx_prefix != first->coinbase_tx_prefix);
        REQUIRE(next->merkle_root != first->merkle_root);
        // The replaced job is still work on this tip, and remembers its shares.
        require_share_error(engine, value, error_duplicate_share);
        auto earlier = value;
        earlier.nonce = 1;
        require_accepted(engine.submit(earlier));
        value.job_id = next->job_id;
        require_accepted(engine.submit(value));

        // A replacement that cannot be built leaves the tip's jobs. A new tip
        // makes them stale even when its own job cannot be built.
        tmpl.bits = 0;
        REQUIRE(engine.on_template(tmpl, paid).empty());
        REQUIRE(engine.has_active_job());
        tmpl.previous_block_hash[0] = 1;
        REQUIRE(engine.on_template(tmpl, paid).empty());
        REQUIRE_FALSE(engine.has_active_job());
        value.nonce = 2;
        require_share_error(engine, value, error_stale_share);
        earlier.nonce = 2;
        require_share_error(engine, earlier, error_stale_share);
    }
}

TEST_CASE("Mining takes a block found on a job that renewal replaced on the same tip", "[sv2 mining]") {
    for (auto const kind : {channel_kind::standard, channel_kind::extended}) {
        work_engine engine(0);
        auto const opened = engine.open(request(0, kind));
        auto tmpl = mining_template();
        auto const tx = std::make_shared<domain::message::transaction>(
            domain::chain::transaction{1, 42, {}, {}});
        tmpl.selection.txs.push_back(tx);
        auto const paid = outputs(tmpl.coinbase_value);
        auto const first = engine.on_channel(opened.channel_id, tmpl, paid);
        REQUIRE(first.has_value());
        data_chunk const extranonce(opened.extranonce_size, 0x42);
        auto const cb = coinbase(*first, opened, extranonce);
        auto const root = bitcoin_hash(build_chunk({cb.hash(), tx->hash()}));
        auto const network = domain::chain::compact::from_compact(tmpl.bits);
        REQUIRE(network.has_value());
        auto const on_first = [&](uint32_t nonce) {
            auto value = share(*first, nonce);
            value.extranonce = extranonce;
            return value;
        };
        for (uint32_t nonce = 0; nonce < max_remembered_shares; ++nonce) {
            auto const outcome = engine.submit(on_first(nonce));
            require_accepted(outcome);
            REQUIRE(outcome.renew == (nonce + 1 == max_remembered_shares));
        }
        // What the session does on renew: fresh work for this channel, same tip.
        auto const renewed = engine.on_channel(opened.channel_id, tmpl, paid);
        REQUIRE(renewed.has_value());

        bool found_block = false;
        bool found_share = false;
        for (uint32_t nonce = max_remembered_shares; nonce < max_remembered_shares + 256
                && ( ! found_block || ! found_share); ++nonce) {
            domain::chain::header const header(first->version, tmpl.previous_block_hash, root,
                first->ntime_start, tmpl.bits, nonce);
            bool const is_block = to_uint256(domain::chain::hash(header)) <= network->big();
            if (is_block && ! found_block) {
                // Checked against the replaced job's own coinbase and merkle
                // root, and taken although that job's history is full.
                auto const result = engine.submit(on_first(nonce));
                require_accepted(result);
                REQUIRE(result.status == share_status::block);
                REQUIRE(result.block);
                REQUIRE(result.block->header() == header);
                REQUIRE(result.block->transactions().front() == cb);
                REQUIRE(result.block->is_valid_merkle_root());
                REQUIRE_FALSE(result.renew);
                require_share_error(engine, on_first(nonce), error_duplicate_share);
                found_block = true;
            } else if ( ! is_block && ! found_share) {
                // A plain share needs room in that history.
                require_share_error(engine, on_first(nonce), error_share_limit);
                found_share = true;
            }
        }
        REQUIRE(found_block);
        REQUIRE(found_share);
        require_share_error(engine, on_first(0), error_duplicate_share);
        auto fresh = share(*renewed);
        fresh.extranonce = extranonce;
        require_accepted(engine.submit(fresh));
    }
}

TEST_CASE("Mining keeps the tip's newest jobs valid and a new tip stales them all", "[sv2 mining]") {
    work_engine engine(0);
    auto const opened = engine.open(request());
    auto tmpl = mining_template();
    auto const paid = outputs(tmpl.coinbase_value);
    std::vector<work_job> jobs;
    for (size_t count = 0; count <= tip_jobs_per_channel; ++count) {
        auto const built = engine.on_template(tmpl, paid);
        REQUIRE(built.size() == 1);
        jobs.push_back(built.front());
    }
    // Past the bound, the oldest job of the tip is stale; the newer ones take
    // shares and still refuse a repeat.
    require_share_error(engine, share(jobs.front()), error_stale_share);
    for (size_t index = 1; index < jobs.size(); ++index) {
        CAPTURE(index);
        require_accepted(engine.submit(share(jobs[index])));
        require_share_error(engine, share(jobs[index]), error_duplicate_share);
    }

    tmpl.previous_block_hash[0] = 1;
    auto const next = engine.on_channel(opened.channel_id, tmpl, paid);
    REQUIRE(next.has_value());
    for (auto const& job : jobs) {
        require_share_error(engine, share(job, 1), error_stale_share);
    }
    require_accepted(engine.submit(share(*next)));
}

TEST_CASE("Mining block size includes the header and transaction count", "[sv2 mining]") {
    work_engine engine(0);
    auto const opened = engine.open(request());
    auto tmpl = mining_template();
    auto const paid = outputs(tmpl.coinbase_value);
    auto const initial = engine.on_channel(opened.channel_id, tmpl, paid);
    REQUIRE(initial.has_value());
    auto const tx = coinbase(*initial, opened);
    auto const block = assemble_block(domain::chain::header{}, tx, {});
    tmpl.size_limit = static_cast<domain::chain::block const&>(block).serialized_size();
    REQUIRE(engine.on_channel(opened.channel_id, tmpl, paid));
    --tmpl.size_limit;
    REQUIRE_FALSE(engine.on_channel(opened.channel_id, tmpl, paid));
    // The jobs already sent on this tip stay valid.
    REQUIRE(engine.has_active_job());
}

TEST_CASE("Mining coinbase preserves the bounded output list across CompactSize encoding", "[sv2 mining]") {
    work_engine engine(0);
    auto const opened = engine.open(request());
    auto const tmpl = mining_template();
    domain::chain::output::list paid(256, outputs(0).front());
    paid.front().set_value(tmpl.coinbase_value);
    auto const job = engine.on_channel(opened.channel_id, tmpl, paid);
    REQUIRE(job.has_value());
    REQUIRE(coinbase(*job, opened).outputs() == paid);
}

TEST_CASE("Mining shares enforce channel job extranonce time version and target", "[sv2 mining]") {
    work_engine engine(0);
    auto const standard = engine.open(request(1));
    auto const extended = engine.open(request(2, channel_kind::extended));
    auto const tmpl = mining_template();
    auto const jobs = engine.on_template(tmpl, outputs(tmpl.coinbase_value));
    REQUIRE(jobs.size() == 2);
    auto value = share(jobs.front());
    value.sequence_number = 42;
    SECTION("unknown channel") { value.channel_id = 0; require_share_error(engine, value, error_invalid_channel_id); }
    SECTION("wrong channel type") { value.extended = true; require_share_error(engine, value, error_invalid_channel_type); }
    SECTION("unknown job") { value.job_id = 0; require_share_error(engine, value, error_invalid_job_id); }
    SECTION("standard extranonce") { value.extranonce = {0}; require_share_error(engine, value, error_invalid_extranonce_size); }
    SECTION("extended extranonce") {
        value = share(jobs.back());
        value.extranonce.resize(extended.extranonce_size - 1);
        require_share_error(engine, value, error_invalid_extranonce_size);
    }
    SECTION("early ntime") { --value.ntime; require_share_error(engine, value, error_invalid_ntime); }
    SECTION("late ntime") { value.ntime += ntime_roll_seconds + 1; require_share_error(engine, value, error_invalid_ntime); }
    SECTION("reserved version bit") { value.version ^= 1; require_share_error(engine, value, error_invalid_version); }
    SECTION("version base bit") { value.version ^= 0x20000000u; require_share_error(engine, value, error_invalid_version); }
    SECTION("rolling bits and ntime endpoints") {
        value.version ^= version_rolling_mask;
        require_accepted(engine.submit(value));
        value.ntime += ntime_roll_seconds;
        require_accepted(engine.submit(value));
    }
    SECTION("duplicate excludes sequence number") {
        require_accepted(engine.submit(value));
        ++value.sequence_number;
        require_share_error(engine, value, error_duplicate_share);
    }
    SECTION("low difficulty") {
        // Every hash misses this share target, but about half meet regtest's
        // network target: those are refused as shares and still submitted.
        auto target = request(3);
        target.max_target = {};
        auto const hard = engine.open(target);
        auto const job = engine.on_channel(hard.channel_id, tmpl, outputs(tmpl.coinbase_value));
        REQUIRE(job.has_value());
        auto const network = domain::chain::compact::from_compact(tmpl.bits);
        REQUIRE(network.has_value());
        bool found_block = false;
        bool found_share = false;
        for (uint32_t nonce = 0; nonce < 256 && ( ! found_block || ! found_share); ++nonce) {
            domain::chain::header const header(job->version, tmpl.previous_block_hash,
                job->merkle_root, job->ntime_start, tmpl.bits, nonce);
            bool const is_block = to_uint256(domain::chain::hash(header)) <= network->big();
            if (is_block && ! found_block) {
                auto const result = engine.submit(share(*job, nonce));
                REQUIRE(result.status == share_status::rejected);
                REQUIRE(result.error_code == error_difficulty_too_low);
                REQUIRE(result.block);
                REQUIRE(result.block->header() == header);
                REQUIRE(result.block->is_valid_merkle_root());
                // Submitted once: a replay is refused without it.
                require_share_error(engine, share(*job, nonce), error_difficulty_too_low);
                found_block = true;
            } else if ( ! is_block && ! found_share) {
                require_share_error(engine, share(*job, nonce), error_difficulty_too_low);
                found_share = true;
            }
        }
        REQUIRE(found_block);
        REQUIRE(found_share);
    }
}

TEST_CASE("Mining target updates apply to future jobs already sent", "[sv2 mining]") {
    for (auto const kind : {channel_kind::standard, channel_kind::extended}) {
        work_engine engine(0);
        auto const opened = engine.open(request(0, kind));
        auto const tmpl = mining_template();
        auto const job = engine.on_channel(opened.channel_id, tmpl, outputs(tmpl.coinbase_value));
        REQUIRE(job.has_value());
        auto value = share(*job);
        value.extranonce.resize(opened.extranonce_size, 0x42);
        auto root = coinbase(*job, opened, value.extranonce).hash();
        for (auto const& sibling : job->merkle_path) root = bitcoin_hash(build_chunk({root, sibling}));
        auto const digest_of = [&](uint32_t nonce) {
            domain::chain::header const header(value.version, tmpl.previous_block_hash, root,
                value.ntime, tmpl.bits, nonce);
            return to_uint256(domain::chain::hash(header));
        };
        auto const network = domain::chain::compact::from_compact(tmpl.bits);
        REQUIRE(network.has_value());
        // About half of regtest hashes are blocks. Above the network target,
        // only the share target decides.
        while (value.nonce < 256 && digest_of(value.nonce) <= network->big()) ++value.nonce;
        auto const digest = digest_of(value.nonce);
        REQUIRE(digest > network->big());
        REQUIRE_FALSE(engine.update(opened.channel_id, 0, maximum_target()).target);

        // Harder: the share meets the target the job was sent with, not the new one.
        auto const below = to_hash_digest(digest - 1);
        auto const harder = engine.update(opened.channel_id, 0, below);
        REQUIRE(harder.target.has_value());
        REQUIRE(*harder.target == below);
        require_share_error(engine, value, error_difficulty_too_low);

        // Easier: the same share meets the new target and still misses the previous one.
        auto const exact = to_hash_digest(digest);
        auto const easier = engine.update(opened.channel_id, 0, exact);
        REQUIRE(easier.target.has_value());
        REQUIRE(*easier.target == exact);
        require_accepted(engine.submit(value));

        // A block hash follows the same rules as a share, and its block is
        // submitted once, when the harder target refuses the share.
        auto block_share = value;
        block_share.nonce = 0;
        while (block_share.nonce < 256 && digest_of(block_share.nonce) > network->big()) {
            ++block_share.nonce;
        }
        auto const block_digest = digest_of(block_share.nonce);
        REQUIRE(block_digest <= network->big());
        REQUIRE(block_digest > 0);
        REQUIRE(engine.update(opened.channel_id, 0, to_hash_digest(block_digest - 1)).target.has_value());
        auto const refused = engine.submit(block_share);
        REQUIRE(refused.status == share_status::rejected);
        REQUIRE(refused.error_code == error_difficulty_too_low);
        REQUIRE(refused.block);
        require_share_error(engine, block_share, error_difficulty_too_low);
        REQUIRE(engine.update(opened.channel_id, 0, to_hash_digest(block_digest)).target.has_value());
        auto const credited = engine.submit(block_share);
        require_accepted(credited);
        REQUIRE(credited.status == share_status::accepted);
        REQUIRE_FALSE(credited.block);
        require_share_error(engine, block_share, error_duplicate_share);
    }
}

TEST_CASE("Mining duplicate history is bounded without accepting replays", "[sv2 mining]") {
    work_engine engine(0);
    auto const opened = engine.open(request());
    auto tmpl = mining_template();
    auto const job = engine.on_channel(opened.channel_id, tmpl, outputs(tmpl.coinbase_value));
    REQUIRE(job.has_value());
    for (uint32_t nonce = 0; nonce < max_remembered_shares; ++nonce) {
        auto const outcome = engine.submit(share(*job, nonce));
        require_accepted(outcome);
        REQUIRE(outcome.renew == (nonce + 1 == max_remembered_shares));
    }
    require_share_error(engine, share(*job), error_duplicate_share);
    // Past the limit only a block is taken, and about half of regtest hashes
    // are blocks: the refused share is one above the network target.
    auto const network = domain::chain::compact::from_compact(tmpl.bits);
    REQUIRE(network.has_value());
    auto const is_block = [&](uint32_t nonce) {
        domain::chain::header const header(job->version, tmpl.previous_block_hash,
            job->merkle_root, job->ntime_start, tmpl.bits, nonce);
        return to_uint256(domain::chain::hash(header)) <= network->big();
    };
    auto plain = static_cast<uint32_t>(max_remembered_shares);
    while (plain < max_remembered_shares + 256 && is_block(plain)) ++plain;
    REQUIRE_FALSE(is_block(plain));
    require_share_error(engine, share(*job, plain), error_share_limit);
    engine.stale_all();
    REQUIRE_FALSE(engine.has_active_job());
    require_share_error(engine, share(*job), error_stale_share);
    tmpl.previous_block_hash[0] = 1;
    auto const next = engine.on_channel(opened.channel_id, tmpl, outputs(tmpl.coinbase_value));
    REQUIRE(next.has_value());
    require_accepted(engine.submit(share(*next)));
    for (size_t count = 0; count < max_jobs_per_channel; ++count) {
        REQUIRE(engine.on_channel(opened.channel_id, tmpl, outputs(tmpl.coinbase_value)));
    }
    require_share_error(engine, share(*job), error_invalid_job_id);
}

TEST_CASE("Mining network target shares assemble the complete BCH block", "[sv2 mining]") {
    for (auto const kind : {channel_kind::standard, channel_kind::extended}) {
        work_engine engine(0);
        auto const opened = engine.open(request(0, kind));
        auto tmpl = mining_template();
        auto const tx = std::make_shared<domain::message::transaction>(
            domain::chain::transaction{1, 42, {}, {}});
        tmpl.selection.txs.push_back(tx);
        auto const paid = outputs(tmpl.coinbase_value);
        auto const job = engine.on_channel(opened.channel_id, tmpl, paid);
        REQUIRE(job.has_value());
        auto value = share(*job);
        value.extranonce.resize(opened.extranonce_size, 0x42);
        auto const cb = coinbase(*job, opened, value.extranonce);
        auto const root = bitcoin_hash(build_chunk({cb.hash(), tx->hash()}));
        auto const network = domain::chain::compact::from_compact(tmpl.bits);
        REQUIRE(network.has_value());
        bool found_block = false;
        bool found_share = false;
        for (uint32_t nonce = 0; nonce < 256 && (! found_block || ! found_share); ++nonce) {
            value.nonce = nonce;
            domain::chain::header const header(value.version, tmpl.previous_block_hash, root,
                value.ntime, tmpl.bits, nonce);
            auto const is_block = to_uint256(domain::chain::hash(header)) <= network->big();
            auto const result = engine.submit(value);
            require_accepted(result);
            REQUIRE(result.shares_sum == 0);
            if (is_block) {
                REQUIRE(result.status == share_status::block);
                REQUIRE(result.block);
                REQUIRE(result.block->header() == header);
                REQUIRE(result.block->transactions().size() == 2);
                REQUIRE(result.block->transactions().front() == cb);
                REQUIRE(result.block->transactions().back() == static_cast<domain::chain::transaction const&>(*tx));
                REQUIRE(result.block->is_valid_merkle_root());
                found_block = true;
            } else {
                REQUIRE(result.status == share_status::accepted);
                REQUIRE_FALSE(result.block);
                found_share = true;
            }
        }
        REQUIRE(found_block);
        REQUIRE(found_share);
    }
}
