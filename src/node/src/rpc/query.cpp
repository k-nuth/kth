// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/rpc/query.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <system_error>
#include <cmath>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>
#include <utility>

#include <fmt/format.h>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/chain/script.hpp>
#include <kth/domain/chain/byte_code_pattern.hpp>
#include <kth/domain/message/version.hpp>
#include <kth/domain/chain/token_data.hpp>
#include <kth/domain/constants/common.hpp>
#include <kth/domain/wallet/cashaddr.hpp>
#include <kth/domain/wallet/payment_address.hpp>
#include <kth/infrastructure/formats/bitcoin.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/byte_writer.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/infrastructure/utility/units.hpp>

#include <kth/node/rpc/json.hpp>

namespace kth::node::rpc {

std::string transaction_to_hex(domain::chain::transaction const& tx) {
    return encode_base16(to_data_chunk(tx, /*wire*/ true));
}

std::string block_to_hex(domain::chain::block const& block) {
    return encode_base16(to_data_chunk(block));
}

std::string render_blockchain_info(blockchain_info const& info) {
    // By height: kth keeps no per-block transaction counts to weigh it by.
    auto const progress = info.headers == 0 ? 1.0
        : std::min(1.0, double(info.blocks) / double(info.headers));

    writer w;
    w.begin_object();
    w.field("chain", info.chain);
    w.field("blocks", uint64_t(info.blocks));
    w.field("headers", uint64_t(info.headers));
    w.field("bestblockhash", encode_hash(info.best_block_hash));
    w.field("difficulty", info.difficulty);
    if (info.progress) {
        w.field("ticks", info.progress->ticks);
        w.field("target_time", info.progress->target_time);
        w.field("next_target_time", info.progress->next_target_time);
    }
    w.field("mediantime", int64_t(info.median_time));
    w.field("verificationprogress", progress);
    w.field("initialblockdownload", info.initial_block_download);
    if (info.chain_work) {
        w.field("chainwork", encode_hash(*info.chain_work));
    }
    w.field("size_on_disk", info.size_on_disk);
    w.field("pruned", info.pruned);
    if (info.prune_height) {
        w.field("pruneheight", uint64_t(*info.prune_height));
    }
    w.field("warnings", "");
    w.end_object();
    return w.str();
}

size_t lowest_stored_height(blockchain::header_index const& index,
                            blockchain::header_index::index_t tip) {
    auto lowest = tip;
    for (auto parent = index.get_parent_index(lowest);
         parent != blockchain::header_index::null_index && index.has_block_data(parent);
         parent = index.get_parent_index(parent)) {
        lowest = parent;
    }
    return size_t(index.get_height(lowest));
}

namespace {

double fee_per_kb(float byte_fee_satoshis) {
    return double(relay_floor_per_kb(byte_fee_satoshis)) / double(kth::satoshi_per_bitcoin);
}

void write_hash_array(writer& w, hash_list const& hashes) {
    w.begin_array();
    for (auto const& h : hashes) {
        w.value(encode_hash(h));
    }
    w.end_array();
}

} // namespace

std::string render_hash_list(hash_list const& hashes) {
    writer w;
    write_hash_array(w, hashes);
    return w.str();
}

uint64_t relay_floor_per_kb(float byte_fee_satoshis) {
    auto const per_kb = std::llround(double(byte_fee_satoshis) * double(1_KB));
    return uint64_t(std::max(per_kb, 0LL));
}

std::string render_mempool_info(blockchain::mempool_totals const& totals,
                                uint64_t minimum_fee_per_kb, uint64_t relay_floor) {
    writer w;
    w.begin_object();
    w.field("size", uint64_t(totals.size));
    w.field("bytes", uint64_t(totals.bytes));
    w.field("total_fee", uint64_t(totals.total_fee));
    w.field_raw("mempoolminfee", satoshi_to_bitcoin(std::max(minimum_fee_per_kb, relay_floor)));
    w.field_raw("minrelaytxfee", satoshi_to_bitcoin(relay_floor));
    w.end_object();
    return w.str();
}

std::string render_mempool_entry(blockchain::mempool_entry_info const& entry,
                                 hash_list const& depends, hash_list const& spentby) {
    writer w;
    w.begin_object();
    w.field("fee", uint64_t(entry.fee));
    w.field("size", uint64_t(entry.size));
    w.field("time", uint64_t(entry.time));
    w.key("depends");
    write_hash_array(w, depends);
    w.key("spentby");
    write_hash_array(w, spentby);
    w.end_object();
    return w.str();
}

std::string render_estimate_fee(float byte_fee_satoshis) {
    writer w;
    w.value(fee_per_kb(byte_fee_satoshis));
    return w.str();
}

std::string render_mempool_accept(mempool_accept_result const& result) {
    writer w;
    w.begin_array();
    w.begin_object();
    w.field("txid", encode_hash(result.txid));
    w.field("allowed", result.allowed);
    if (result.allowed) {
        w.field("size", result.size);
        w.field("vsize", result.vsize);
        w.key("fees").begin_object();
        w.field_raw("base", satoshi_to_bitcoin(result.fee));
        // Whole satoshis per 1000 virtual bytes, truncated, as the mempool
        // compares them. No overflow: a fee is at most the 21 million BCH
        // supply, so a thousand times it fits.
        uint64_t const per_kb = blockchain::fee_per_kb(result.fee, result.vsize);
        w.field_raw("effective-feerate", satoshi_to_bitcoin(per_kb));
        w.end_object();
    } else {
        w.field("reject-reason", result.reject_reason);
        if ( ! result.reject_details.empty()) {
            w.field("reject-details", result.reject_details);
        }
    }
    w.end_object();
    w.end_array();
    return w.str();
}

std::string render_network_hash_ps(uint256_t const& work_before, uint256_t const& work_at_end,
                                   uint32_t min_time, uint32_t max_time) {
    writer w;
    if (max_time <= min_time || work_at_end < work_before) {
        w.value(0.0);
    } else {
        uint256_t const work = work_at_end - work_before;
        w.value(work.convert_to<double>() / double(max_time - min_time));
    }
    return w.str();
}

namespace {

// An output script's kind as the scriptPubKey "type", and the addresses it
// pays with the number of signatures that takes; no addresses for an
// unspendable or unrecognized script.
struct script_destination {
    std::string_view type;
    size_t required = 0;
    std::vector<std::string> addresses;
};

script_destination describe_output_script(domain::chain::script const& script,
                                          domain::config::network net) {
    using domain::machine::script_pattern;
    using domain::wallet::payment_address;
    auto const mainnet = net == domain::config::network::mainnet;
    auto const p2kh = mainnet ? payment_address::mainnet_p2kh : payment_address::testnet_p2kh;
    auto const p2sh = mainnet ? payment_address::mainnet_p2sh : payment_address::testnet_p2sh;

    script_destination out;
    switch (script.output_pattern()) {
        case script_pattern::pay_to_public_key_hash:
            out.type = "pubkeyhash";
            break;
        case script_pattern::pay_to_script_hash:
        case script_pattern::pay_to_script_hash_32:
            out.type = "scripthash";
            break;
        case script_pattern::pay_to_public_key:
            out.type = "pubkey";
            break;
        case script_pattern::pay_to_multisig: {
            // <m> <pubkey>... <n> checkmultisig
            out.type = "multisig";
            auto const ops = script.operations();
            out.required = size_t(uint8_t(ops.front().code()) -
                                       uint8_t(domain::machine::opcode::push_positive_1) + 1);
            for (auto it = ops.begin() + 1; it + 2 < ops.end(); ++it) {
                auto const address = payment_address::from_shorthash(bitcoin_short_hash(it->data()), p2kh);
                if (address) {
                    out.addresses.push_back(address->encoded_cashaddr(net));
                }
            }
            return out;
        }
        case script_pattern::null_data:
            out.type = "nulldata";
            return out;
        default:
            out.type = "nonstandard";
            return out;
    }
    for (auto const& address : payment_address::extract_output(script, p2kh, p2sh)) {
        out.addresses.push_back(address.encoded_cashaddr(net));
    }
    out.required = out.addresses.empty() ? 0 : 1;
    return out;
}

std::string_view capability_name(domain::chain::capability_t capability) {
    switch (capability) {
        case domain::chain::capability_t::mut:
            return "mutable";
        case domain::chain::capability_t::minting:
            return "minting";
        default:
            return "none";
    }
}

// The "byteCodePattern" object: the SHA-256 of the pattern (in byte order),
// the pattern as hex and as script text, the pushed data, and "error" only
// for a script that ends in the middle of a push.
void write_byte_code_pattern(writer& w, data_chunk const& script, domain::script_flags_t flags) {
    auto const parsed = domain::chain::make_byte_code_pattern(script);
    w.key("byteCodePattern").begin_object();
    w.field("fingerprint", encode_base16(sha256_hash(parsed.pattern)));
    w.field("pattern", encode_base16(parsed.pattern));
    w.field("patternAsm", domain::chain::script{parsed.pattern, false}.to_string(flags));
    w.key("data").begin_array();
    for (auto const& datum : parsed.data) {
        w.value(encode_base16(datum));
    }
    w.end_array();
    if (parsed.error) {
        w.field("error", true);
    }
    w.end_object();
}

// A "scriptPubKey" object: asm, hex, and the kind with its addresses, then
// the byteCodePattern object when asked for.
void write_script_pubkey(writer& w, domain::chain::script const& script,
                         domain::config::network net, domain::script_flags_t flags,
                         bool patterns = false) {
    auto const destination = describe_output_script(script, net);
    w.key("scriptPubKey").begin_object();
    w.field("asm", script.to_string(flags));
    w.field("hex", encode_base16(script.bytes()));
    if ( ! destination.addresses.empty()) {
        w.field("reqSigs", uint64_t(destination.required));
    }
    w.field("type", destination.type);
    if ( ! destination.addresses.empty()) {
        w.key("addresses").begin_array();
        for (auto const& address : destination.addresses) {
            w.value(address);
        }
        w.end_array();
    }
    if (patterns) {
        write_byte_code_pattern(w, script.bytes(), flags);
    }
    w.end_object();
}

// A "tokenData" object: category, fungible amount and the NFT, if any.
void write_token_data(writer& w, domain::chain::token_data_t const& token) {
    w.key("tokenData").begin_object();
    w.field("category", encode_hash(token.id));
    w.field("amount", std::to_string(domain::chain::get_amount(token)));
    if (domain::chain::has_nft(token)) {
        w.key("nft").begin_object();
        w.field("capability", capability_name(domain::chain::get_nft_capability(token)));
        w.field("commitment", encode_base16(domain::chain::get_nft_commitment(token)));
        w.end_object();
    }
    w.end_object();
}

} // namespace

namespace {

// The decoderawtransaction fields, into an object the caller has opened.
void write_transaction_fields(writer& w, domain::chain::transaction const& tx,
                              domain::config::network net, domain::script_flags_t flags,
                              bool patterns = false) {
    w.field("txid", encode_hash(tx.hash()));
    w.field("hash", encode_hash(tx.hash()));
    w.field("version", int64_t(tx.version()));
    w.field("size", uint64_t(tx.serialized_size(true)));
    w.field("locktime", int64_t(tx.locktime()));

    w.key("vin").begin_array();
    for (auto const& input : tx.inputs()) {
        w.begin_object();
        if (tx.is_coinbase()) {
            w.field("coinbase", encode_base16(input.script().bytes()));
        } else {
            w.field("txid", encode_hash(input.previous_output().hash()));
            w.field("vout", int64_t(input.previous_output().index()));
            w.key("scriptSig").begin_object();
            w.field("asm", input.script().to_string(flags));
            w.field("hex", encode_base16(input.script().bytes()));
            if (patterns) {
                write_byte_code_pattern(w, input.script().bytes(), flags);
            }
            w.end_object();
        }
        w.field("sequence", int64_t(input.sequence()));
        w.end_object();
    }
    w.end_array();

    w.key("vout").begin_array();
    uint64_t n = 0;
    for (auto const& output : tx.outputs()) {
        w.begin_object();
        w.field_raw("value", satoshi_to_bitcoin(output.value()));
        w.field("n", n++);
        write_script_pubkey(w, output.script(), net, flags, patterns);
        if (auto const& token = output.token_data()) {
            write_token_data(w, *token);
        }
        w.end_object();
    }
    w.end_array();
}

} // namespace

std::string render_transaction(domain::chain::transaction const& tx,
                               domain::config::network net, domain::script_flags_t flags) {
    writer w;
    w.begin_object();
    write_transaction_fields(w, tx, net, flags);
    w.end_object();
    return w.str();
}

std::string render_transaction_verbose(domain::chain::transaction const& tx,
                                       domain::config::network net, domain::script_flags_t flags,
                                       std::optional<transaction_location> const& location) {
    writer w;
    w.begin_object();
    write_transaction_fields(w, tx, net, flags);
    w.field("hex", transaction_to_hex(tx));
    if (location) {
        auto const active = location->confirmations >= 0;
        w.field("blockhash", encode_hash(location->block_hash));
        if (active) {
            w.field("confirmations", location->confirmations);
            if (location->confirmations_ticks) {
                w.field("confirmations_ticks", *location->confirmations_ticks);
            }
            w.field("time", int64_t(location->block_time));
            w.field("blocktime", int64_t(location->block_time));
        } else {
            w.field("confirmations", int64_t(0));
            if (location->confirmations_ticks) {
                w.field("confirmations_ticks", int64_t(0));
            }
        }
        w.field("in_active_chain", active);
    }
    w.end_object();
    return w.str();
}

std::optional<std::vector<uint64_t>> transaction_fees(domain::chain::block const& block,
                                                      std::span<domain::chain::output const> spent) {
    auto const& txs = block.transactions();
    std::vector<uint64_t> fees(txs.size(), 0);
    size_t used = 0;
    for (size_t i = 1; i < txs.size(); ++i) {
        uint64_t in = 0;
        for (size_t j = 0; j < txs[i].inputs().size(); ++j) {
            if (used == spent.size()) return std::nullopt;
            in += spent[used++].value();
        }
        uint64_t out = 0;
        for (auto const& output : txs[i].outputs()) {
            out += output.value();
        }
        if (out > in) return std::nullopt;
        fees[i] = in - out;
    }
    if (used != spent.size()) return std::nullopt;
    return fees;
}

std::string render_block_verbose(domain::chain::block const& block, block_location const& location,
                                 bool with_transactions,
                                 domain::config::network net, domain::script_flags_t flags,
                                 bool patterns,
                                 std::span<uint64_t const> fees) {
    auto const& header = block.header();
    // One fee for each transaction, or none at all.
    auto const with_fees = fees.size() == block.transactions().size();
    size_t place = 0;
    writer w;
    w.begin_object();
    w.field("hash", encode_hash(block.hash()));
    w.field("confirmations", location.confirmations);
    if (location.confirmations_ticks) {
        w.field("confirmations_ticks", *location.confirmations_ticks);
    }
    w.field("size", uint64_t(block.serialized_size()));
    w.field("height", uint64_t(location.height));
    if (location.progress) {
        w.field("ticks", location.progress->ticks);
        w.field("target_time", location.progress->target_time);
        w.field("next_target_time", location.progress->next_target_time);
    }
    w.field("version", int64_t(header.version()));
    w.field("versionHex", fmt::format("{:08x}", header.version()));
    w.field("merkleroot", encode_hash(header.merkle()));
    w.key("tx").begin_array();
    for (auto const& tx : block.transactions()) {
        if (with_transactions) {
            w.begin_object();
            write_transaction_fields(w, tx, net, flags, patterns);
            // The coinbase pays no fee.
            if (with_fees && place != 0) {
                w.field_raw("fee", satoshi_to_bitcoin(fees[place]));
            }
            w.field("hex", transaction_to_hex(tx));
            w.end_object();
        } else {
            w.value(encode_hash(tx.hash()));
        }
        ++place;
    }
    w.end_array();
    w.field("time", int64_t(header.timestamp()));
    w.field("mediantime", int64_t(location.median_time));
    w.field("nonce", int64_t(header.nonce()));
    w.field("bits", encode_base16(header.bits()));
    w.field("difficulty", blockchain::difficulty_from_bits(header.bits()));
    if (location.chain_work) {
        w.field("chainwork", encode_hash(*location.chain_work));
    }
    w.field("nTx", uint64_t(block.transactions().size()));
    if (header.previous_block_hash() != null_hash) {
        w.field("previousblockhash", encode_hash(header.previous_block_hash()));
    }
    if (location.next_block_hash) {
        w.field("nextblockhash", encode_hash(*location.next_block_hash));
    }
    w.end_object();
    return w.str();
}

namespace {

// The statistics getblockstats reports, in the order it reports them.
constexpr std::array<std::string_view, 25> block_stat_names{
    "avgfee", "avgfeerate", "avgtxsize", "blockhash", "feerate_percentiles", "height", "ins",
    "maxfee", "maxfeerate", "maxtxsize", "medianfee", "mediantime", "mediantxsize", "minfee",
    "minfeerate", "mintxsize", "outs", "subsidy", "time", "total_out", "total_size", "totalfee",
    "txs", "utxo_increase", "utxo_size_inc"};
static_assert(std::ranges::is_sorted(block_stat_names));

// The ones that need the outputs the block spends.
constexpr std::array<std::string_view, 10> spent_stat_names{
    "avgfee", "avgfeerate", "feerate_percentiles", "maxfee", "maxfeerate", "medianfee",
    "minfee", "minfeerate", "totalfee", "utxo_size_inc"};
static_assert(std::ranges::is_sorted(spent_stat_names));

// What an output adds to the UTXO set beyond its own serialized size, as other
// nodes estimate it: its outpoint (36 bytes), the height it was created at (4)
// and whether a coinbase created it (1).
constexpr int64_t utxo_entry_overhead = 36 + 4 + 1;

// The middle one of `values`, or the mean of the two middle ones rounded down.
// Zero when there are none.
template <typename T>
T truncated_median(std::vector<T> values) {
    if (values.empty()) {
        return T{};
    }
    std::ranges::sort(values);
    auto const middle = values.size() / 2;
    return values.size() % 2 == 0 ? (values[middle - 1] + values[middle]) / 2 : values[middle];
}

// The smallest and the largest of `values`. Zero for both when there are none.
template <typename T>
std::pair<T, T> extremes(std::vector<T> const& values) {
    if (values.empty()) {
        return {};
    }
    auto const [low, high] = std::ranges::minmax(values);
    return {low, high};
}

// The feerates at the 10th, 25th, 50th, 75th and 90th percentile of the bytes
// of the transactions, taken in order of feerate, each weighing its size.
// Zeros when there are none.
std::array<uint64_t, 5> feerate_percentiles(std::vector<uint64_t> const& feerates,
                                            std::vector<int64_t> const& sizes, int64_t total_size) {
    std::array<uint64_t, 5> result{};
    std::vector<std::pair<uint64_t, int64_t>> weighed;
    weighed.reserve(feerates.size());
    for (size_t i = 0; i < feerates.size(); ++i) {
        weighed.emplace_back(feerates[i], sizes[i]);
    }
    std::ranges::sort(weighed);
    std::array<double, 5> const weights{total_size / 10.0, total_size / 4.0, total_size / 2.0,
        (total_size * 3.0) / 4.0, (total_size * 9.0) / 10.0};
    size_t next = 0;
    int64_t cumulative = 0;
    for (auto const& [feerate, size] : weighed) {
        cumulative += size;
        while (next < result.size() && double(cumulative) >= weights[next]) {
            result[next++] = feerate;
        }
    }
    return result;
}

bool is_block_stat(std::string_view name) {
    return std::ranges::binary_search(block_stat_names, name);
}

} // namespace

bool block_stats_need_spent(std::span<std::string const> selected) {
    return selected.empty() || std::ranges::any_of(selected, [](std::string const& name) {
        return std::ranges::binary_search(spent_stat_names, std::string_view{name});
    });
}

std::optional<std::string> unknown_block_stat(std::span<std::string const> selected) {
    std::optional<std::string> first;
    for (auto const& name : selected) {
        if ( ! is_block_stat(name) && ( ! first || name < *first)) {
            first = name;
        }
    }
    return first;
}

std::optional<std::string> render_block_stats(domain::chain::block const& block,
                                              block_stats_location const& location,
                                              std::optional<std::span<domain::chain::output const>> spent,
                                              std::span<std::string const> selected) {
    if ( ! spent && block_stats_need_spent(selected)) {
        return std::nullopt;
    }
    auto const& txs = block.transactions();

    // Every output the block creates adds to the UTXO set, the coinbase's
    // included, and every one it spends takes away.
    int64_t utxo_size_inc = 0;
    std::vector<uint64_t> fees(txs.size(), 0);
    if (spent) {
        auto computed = transaction_fees(block, *spent);
        if ( ! computed) {
            return std::nullopt;
        }
        fees = std::move(*computed);
        for (auto const& output : *spent) {
            utxo_size_inc -= int64_t(output.serialized_size(true)) + utxo_entry_overhead;
        }
    }

    int64_t inputs = 0;
    int64_t outputs = 0;
    uint64_t total_out = 0;
    int64_t total_size = 0;
    uint64_t total_fee = 0;
    // One of each for every transaction after the coinbase.
    std::vector<int64_t> sizes;
    std::vector<uint64_t> paid;
    std::vector<uint64_t> feerates;
    for (size_t i = 0; i < txs.size(); ++i) {
        auto const& tx = txs[i];
        outputs += int64_t(tx.outputs().size());
        uint64_t tx_out = 0;
        for (auto const& output : tx.outputs()) {
            tx_out += output.value();
            utxo_size_inc += int64_t(output.serialized_size(true)) + utxo_entry_overhead;
        }
        // The coinbase spends nothing, and what it pays is the reward.
        if (i == 0) {
            continue;
        }
        inputs += int64_t(tx.inputs().size());
        total_out += tx_out;
        auto const size = int64_t(tx.serialized_size(true));
        sizes.push_back(size);
        total_size += size;
        paid.push_back(fees[i]);
        total_fee += fees[i];
        feerates.push_back(fees[i] / uint64_t(size));
    }
    auto const count = uint64_t(sizes.size());
    auto const [min_fee, max_fee] = extremes(paid);
    auto const [min_feerate, max_feerate] = extremes(feerates);
    auto const [min_size, max_size] = extremes(sizes);

    auto const wanted = [&](std::string_view name) {
        return selected.empty() || std::ranges::any_of(selected, [&](std::string const& stat) {
            return stat == name;
        });
    };
    writer w;
    auto const amount = [&](std::string_view name, uint64_t satoshis) {
        if (wanted(name)) {
            w.field_raw(name, satoshi_to_bitcoin(satoshis));
        }
    };
    auto const number = [&](std::string_view name, int64_t value) {
        if (wanted(name)) {
            w.field(name, value);
        }
    };
    w.begin_object();
    amount("avgfee", count == 0 ? 0 : total_fee / count);
    amount("avgfeerate", total_size == 0 ? 0 : total_fee / uint64_t(total_size));
    number("avgtxsize", count == 0 ? 0 : total_size / int64_t(count));
    if (wanted("blockhash")) {
        w.field("blockhash", encode_hash(block.hash()));
    }
    if (wanted("feerate_percentiles")) {
        w.key("feerate_percentiles").begin_array();
        for (auto const feerate : feerate_percentiles(feerates, sizes, total_size)) {
            w.value_raw(satoshi_to_bitcoin(feerate));
        }
        w.end_array();
    }
    number("height", int64_t(location.height));
    number("ins", inputs);
    amount("maxfee", max_fee);
    amount("maxfeerate", max_feerate);
    number("maxtxsize", max_size);
    amount("medianfee", truncated_median(paid));
    number("mediantime", int64_t(location.median_time));
    number("mediantxsize", truncated_median(sizes));
    amount("minfee", min_fee);
    amount("minfeerate", min_feerate);
    number("mintxsize", min_size);
    number("outs", outputs);
    amount("subsidy", location.subsidy);
    number("time", int64_t(block.header().timestamp()));
    amount("total_out", total_out);
    number("total_size", total_size);
    amount("totalfee", total_fee);
    number("txs", int64_t(txs.size()));
    number("utxo_increase", outputs - inputs);
    number("utxo_size_inc", utxo_size_inc);
    w.end_object();
    return w.str();
}

namespace {

constexpr std::string_view tip_status_name(blockchain::header_index::tip_status status) noexcept {
    using enum blockchain::header_index::tip_status;
    switch (status) {
        case active: return "active";
        case valid_headers: return "valid-headers";
        case headers_only: return "headers-only";
    }
    std::unreachable();
}

} // namespace

std::string render_chain_tips(std::vector<chain_tip> const& tips) {
    writer w;
    w.begin_array();
    for (auto const& tip : tips) {
        w.begin_object();
        w.field("height", uint64_t(tip.height));
#if defined(KTH_CURRENCY_BCH)
        w.field("ticks", tip.ticks);
#endif
        w.field("hash", encode_hash(tip.hash));
        w.field("branchlen", uint64_t(tip.branch_length));
        w.field("status", tip_status_name(tip.status));
        w.end_object();
    }
    w.end_array();
    return w.str();
}

std::string render_tx_out(hash_digest const& best_block, int64_t confirmations,
                          domain::chain::output const& output, bool coinbase,
                          domain::config::network net, domain::script_flags_t flags,
                          std::optional<int64_t> confirmations_ticks) {
    writer w;
    w.begin_object();
    w.field("bestblock", encode_hash(best_block));
    w.field("confirmations", confirmations);
    if (confirmations_ticks) w.field("confirmations_ticks", *confirmations_ticks);
    w.field_raw("value", satoshi_to_bitcoin(output.value()));
    write_script_pubkey(w, output.script(), net, flags);
    if (auto const& token = output.token_data()) {
        write_token_data(w, *token);
    }
    w.field("coinbase", coinbase);
    w.end_object();
    return w.str();
}

namespace {

// "1.5.2" -> 1050200, the integer clients compare node versions with. A part
// that is missing or not a number counts as 0.
uint64_t version_number(std::string_view version) {
    uint64_t number = 0;
    for (uint64_t const scale : {1000000u, 10000u, 100u}) {
        uint64_t part = 0;
        auto const [end, ec] = std::from_chars(version.data(), version.data() + version.size(), part);
        if (ec != std::errc{}) {
            break;
        }
        number += part * scale;
        version.remove_prefix(size_t(end - version.data()));
        if (version.empty() || version.front() != '.') {
            break;
        }
        version.remove_prefix(1);
    }
    return number;
}

// The names of the service bits in `services`, by bit order.
std::vector<std::string> service_names(uint64_t services) {
    using service = domain::message::version::service;
    std::vector<std::string> names;
    for (unsigned bit = 0; bit < 64; ++bit) {
        auto const flag = uint64_t(1) << bit;
        if ((services & flag) == 0) {
            continue;
        }
        switch (flag) {
            case service::node_network: names.emplace_back("NETWORK"); break;
            case service::node_getutxo: names.emplace_back("GETUTXO"); break;
            case service::node_bloom: names.emplace_back("BLOOM"); break;
#if defined(KTH_CURRENCY_BCH)
            case service::node_xthin: names.emplace_back("XTHIN"); break;
            case service::node_bitcoin_cash: names.emplace_back("BITCOIN_CASH"); break;
            case service::node_graphene: names.emplace_back("GRAPHENE"); break;
            case service::node_compact_filters: names.emplace_back("CF"); break;
            case service::node_extversion: names.emplace_back("EXTVERSION"); break;
#endif
            case service::node_network_limited: names.emplace_back("NETWORK_LIMITED"); break;
            default: names.push_back(fmt::format("UNKNOWN[2^{}]", bit)); break;
        }
    }
    return names;
}

} // namespace

std::string render_network_info(network_info const& info) {
    writer w;
    w.begin_object();
    w.field("version", version_number(info.version));
    w.field("subversion", info.subversion);
    w.field("protocolversion", uint64_t(info.protocol_version));
    w.field("localservices", fmt::format("{:016x}", info.services));
    w.key("localservicesnames").begin_array();
    for (auto const& name : service_names(info.services)) {
        w.value(name);
    }
    w.end_array();
    w.field("localrelay", info.relay);
    w.field("networkactive", info.active);
    w.field("connections", uint64_t(info.connections));
    w.field("relayfee", fee_per_kb(info.byte_fee_satoshis));
    w.field("warnings", "");
    w.end_object();
    return w.str();
}

std::string render_raw_mempool_verbose(std::vector<mempool_listing> const& listings) {
    writer w;
    w.begin_object();
    for (auto const& listing : listings) {
        w.key(encode_hash(listing.txid)).begin_object();
        auto const fee = satoshi_to_bitcoin(listing.fee);
        w.key("fees").begin_object();
        w.field_raw("base", fee);
        w.field_raw("modified", fee);
        w.end_object();
        w.field("size", uint64_t(listing.size));
        w.field("time", listing.time);
        w.key("depends");
        write_hash_array(w, listing.depends);
        w.key("spentby");
        write_hash_array(w, listing.spentby);
        w.end_object();
    }
    w.end_object();
    return w.str();
}

std::string header_to_hex(domain::chain::header const& header) {
    return encode_base16(to_data_chunk(header, /*wire*/ true));
}

std::string render_block_header(domain::chain::header const& header,
                                size_t height, hash_digest const& hash,
                                int64_t confirmations,
                                std::optional<chain_progress> progress,
                                std::optional<int64_t> confirmations_ticks) {
    writer w;
    w.begin_object();
    w.field("hash", encode_hash(hash));
    w.field("confirmations", confirmations);
    if (confirmations_ticks) w.field("confirmations_ticks", *confirmations_ticks);
    w.field("height", uint64_t(height));
    if (progress) {
        w.field("ticks", progress->ticks);
        w.field("target_time", progress->target_time);
        w.field("next_target_time", progress->next_target_time);
    }
    w.field("version", int64_t(header.version()));
    w.field("previousblockhash", encode_hash(header.previous_block_hash()));
    w.field("merkleroot", encode_hash(header.merkle()));
    w.field("time", int64_t(header.timestamp()));
    w.field("bits", encode_base16(header.bits()));
    w.field("nonce", int64_t(header.nonce()));
    w.end_object();
    return w.str();
}

std::string render_validate_address(std::string_view address, domain::config::network net) {
    using domain::chain::script;
    using domain::wallet::payment_address;
    namespace cashaddr = domain::wallet::cashaddr;

    auto const invalid = [] {
        writer w;
        w.begin_object();
        w.field("isvalid", false);
        w.end_object();
        return w.str();
    };

    auto const parsed = payment_address::parse_from(address, net);
    if ( ! parsed) {
        return invalid();
    }

    // parse_from holds a cashaddr to this network's prefix, but takes a legacy
    // address of any network, so the version byte is checked here.
    auto const mainnet = net == domain::config::network::mainnet;
    auto const p2kh = mainnet ? payment_address::mainnet_p2kh : payment_address::testnet_p2kh;
    auto const p2sh = mainnet ? payment_address::mainnet_p2sh : payment_address::testnet_p2sh;
    if (parsed->version() != p2kh && parsed->version() != p2sh) {
        return invalid();
    }
    auto const is_script = parsed->version() == p2sh;

    // The output the address pays to. No standard output pays to a 32-byte
    // public key hash.
    auto const short_hash_address = parsed->hash_span().size() == short_hash_size;
    if ( ! short_hash_address && ! is_script) {
        return invalid();
    }
    script const pays_to{short_hash_address
        ? (is_script ? script::to_pay_script_hash_pattern(parsed->hash20())
                     : script::to_pay_public_key_hash_pattern(parsed->hash20()))
        : script::to_pay_script_hash_32_pattern(parsed->hash32())};

    // The cashaddr payload: the input's own, or for a legacy address that of
    // its plain cashaddr form. Its first 5-bit group is the address type, and
    // types 2 and 3 are the token-aware P2PKH and P2SH. Re-encoding it under
    // the network's prefix keeps the input's token signal.
    auto const prefix = std::string(payment_address::cashaddr_prefix_for(net));
    auto payload = cashaddr::decode(std::string(address), prefix).second;
    if (payload.empty()) {
        payload = cashaddr::decode(parsed->encoded_cashaddr(false), "").second;
    }
    if (payload.empty()) {
        return invalid();
    }

    writer w;
    w.begin_object();
    w.field("isvalid", true);
    w.field("address", cashaddr::encode(prefix, payload));
    w.field("scriptPubKey", encode_base16(pays_to.bytes()));
    w.field("isscript", is_script);
    w.field("istokenaware", (payload.front() & 0x02) != 0);
    w.end_object();
    return w.str();
}


} // namespace kth::node::rpc
