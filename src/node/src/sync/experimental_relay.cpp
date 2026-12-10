// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sync/experimental_relay.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <unordered_map>

#include <asio/as_tuple.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/this_coro.hpp>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/chain/chain_state.hpp>
#include <kth/domain/message/block.hpp>
#include <kth/domain/message/header.hpp>
#include <kth/domain/message/get_data.hpp>
#include <kth/infrastructure/message/message_tools.hpp>
#include <kth/infrastructure/utility/pseudo_random.hpp>
#include <kth/node/detail/header_ingest.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/p2p_node.hpp>

namespace kth::node::sync {

struct relay_fallback {
    hash_digest hash;
    ::asio::experimental::select_channel<bool> answered{1};

    explicit relay_fallback(hash_digest const& block_hash) : hash(block_hash) {}
};

void observe_relay_fallback(network::peer_session& peer, network::raw_message const& raw) {
    auto const& waiting = peer.experimental_fallback();
    if (!waiting) {
        return;
    }
    byte_reader reader(raw.payload);
    auto const candidate = domain::chain::header::from_data(reader);
    if (candidate && domain::chain::hash(*candidate) == waiting->hash) {
        (void)waiting->answered.try_send(true);
    }
}

namespace {

using block = domain::message::block;
using header = domain::chain::header;
using transaction = domain::chain::transaction;

class encoder {
public:
    explicit encoder(uint8_t kind) : bytes_{kind} {}

    template <typename T>
    void number(T value) {
        for (size_t byte = 0; byte < sizeof(T); ++byte) {
            bytes_.push_back(static_cast<uint8_t>(value >> (byte * 8)));
        }
    }

    void bytes(byte_span data) {
        bytes_.insert(bytes_.end(), data.begin(), data.end());
    }

    void put(header const& value) {
        auto const start = bytes_.size();
        bytes_.resize(start + header::satoshi_fixed_size());
        byte_writer writer(std::span{bytes_}.subspan(start));
        (void)value.to_data(writer, true);
    }

    bool put(transaction const& value) {
        auto const length = value.serialized_size(true);
        if (bytes_.size() > relay_max_payload || length > relay_max_payload - bytes_.size()) {
            return false;
        }
        auto const start = bytes_.size();
        bytes_.resize(start + length);
        byte_writer writer(std::span{bytes_}.subspan(start));
        return value.to_data(writer, true).has_value();
    }

    relay_command finish() && { return {std::move(bytes_)}; }

private:
    data_chunk bytes_;
};

bool usable_header(blockchain::block_chain& chain, header const& candidate) {
    auto const view = chain.chain_view();
    if (!view || !view->state || candidate.previous_block_hash() != view->tip_hash) {
        return false;
    }
    auto const height = chain.headers().active_tip_height();
    if (height < 0 || size_t(height) > view->connected_tip_height + 1
            || !chain.synchronization(*view, height).fresh) {
        return false;
    }
    auto const hash = domain::chain::hash(candidate);
    auto const retarget = view->state->network() != domain::config::network::regtest;
    return !candidate.check(hash, retarget) && !candidate.accept(*view->state, hash);
}

::asio::awaitable<void> fallback(p2p_node& network, network::peer_session& peer,
    header const& candidate, bool request_compact) {
    using domain::message::inventory_vector;
    if (request_compact) {
        auto const hash = domain::chain::hash(candidate);
        auto const get = domain::message::get_data::create({{inventory_vector::type_id::compact_block, hash}});
        auto waiting = std::make_shared<relay_fallback>(hash);
        peer.experimental_fallback() = waiting;
        bool answered = false;
        if (get && peer.try_send(*get)) {
            auto executor = co_await ::asio::this_coro::executor;
            auto completion = co_await ::asio::experimental::make_select(
                ::asio::experimental::receive(waiting->answered),
                ::asio::experimental::after(std::chrono::steady_clock::now() + std::chrono::milliseconds(750))
            ).async_wait(executor, {}, network.stop_token(), ::asio::as_tuple(::asio::deferred));
            auto const& [ec, selected] = completion;
            answered = !ec && selected.index == 0;
        }
        peer.experimental_fallback().reset();
        if (answered) {
            co_return;
        }
    }
    if (!network.header_ingest().submit(peer.shared_from_this(), {domain::message::header{candidate}})) {
        spdlog::debug("[experimental relay] Header ingest deferred for [{}]", peer.authority());
    }
}

::asio::awaitable<bool> connect_block(blockchain::block_chain& chain, header const& candidate,
    transaction::list transactions, size_t count) {
    if (transactions.empty() || transactions.size() != count) {
        co_return false;
    }
    std::vector<std::pair<hash_digest, size_t>> positions;
    positions.reserve(count - 1);
    for (size_t index = 1; index < count; ++index) {
        positions.emplace_back(transactions[index].hash(), index);
    }
    std::ranges::sort(positions, [](auto const& left, auto const& right) {
        auto const& a = left.first;
        auto const& b = right.first;
        return std::lexicographical_compare(a.rbegin(), a.rend(), b.rbegin(), b.rend());
    });
    hash_list txids{transactions.front().hash()};
    txids.reserve(count);
    transaction::list ordered;
    ordered.reserve(count);
    ordered.push_back(std::move(transactions.front()));
    for (auto const& [txid, index] : positions) {
        txids.push_back(txid);
        ordered.push_back(std::move(transactions[index]));
    }
    auto const rebuilt = std::make_shared<block const>(candidate, std::move(ordered));
    if (!rebuilt->is_valid_merkle_root(txids)) {
        co_return false;
    }
    auto const result = co_await chain.submit_block(rebuilt);
    co_return !result.error || result.error == error::duplicate_block;
}

} // namespace

namespace {
constexpr uint8_t inventory_offer = 1;
constexpr uint8_t inventory_ack = 2;
constexpr uint8_t block_announcement = 3;
constexpr uint8_t template_offer = 4;
constexpr uint8_t template_ack = 5;
constexpr uint8_t template_block = 6;
constexpr size_t max_template_unconfirmed = 8'192;
constexpr auto template_retry = std::chrono::seconds(2);
constexpr auto template_offer_interval = std::chrono::milliseconds(250);
constexpr uint8_t bitmap_selection = 0;
constexpr uint8_t gap_selection = 1;
constexpr size_t max_inventory_slots = 200'000;
constexpr size_t max_retained_bytes = 32 * 1024 * 1024;

// Without a bandwidth estimate, limit how much extra data we speculate on.
constexpr size_t extra_bytes_over_compact = 16 * 1024;
constexpr size_t short_id_bytes = 6;
constexpr size_t shared_fields_size = 1 + 4 + 8 + 4 + 4 + 1;

constexpr size_t bitmap_size(size_t count) { return (count + 7) / 8; }

bool selected(byte_span bitmap, size_t index) {
    return (bitmap[index / 8] >> (index % 8)) & 1;
}

void select(data_chunk& bitmap, size_t index) {
    bitmap[index / 8] |= static_cast<uint8_t>(1u << (index % 8));
}

bool valid_bitmap(byte_span bitmap, size_t count) {
    return count % 8 == 0 || (bitmap.back() >> (count % 8)) == 0;
}
} // namespace

struct relay_template {
    uint64_t id;
    hash_digest parent;
    size_t count;
    hash_list branch;
};

struct relay_peer {
    bool negotiated{false};
    bool templates_enabled{false};
    bool templates_negotiated{false};
    struct incoming_template {
        relay_template announcement;
        std::vector<transaction_const_ptr> transactions;
    };
    std::optional<incoming_template> incoming;
    std::shared_ptr<relay_template const> outgoing;
    bool template_acknowledged{false};
    std::chrono::steady_clock::time_point last_offer{};
    std::chrono::steady_clock::time_point next_incoming_offer{};
    std::optional<hash_digest> received_template_tip;

    using index_type = std::unordered_map<hash_digest, uint32_t, blockchain::salted_txid_hasher>;

    uint64_t offered_generation = pseudo_random::generate<uint64_t>();
    hash_list offered;
    index_type acknowledged{0, {pseudo_random::generate<uint64_t>(), pseudo_random::generate<uint64_t>()}};

    index_type awaiting_body{0, {pseudo_random::generate<uint64_t>(), pseudo_random::generate<uint64_t>()}};
    std::optional<uint64_t> retained_generation;
    std::vector<transaction_const_ptr> retained;
    size_t retained_bytes = 0;
};

namespace {

void send_template_offer(network::peer_session& peer, relay_peer& state,
    std::shared_ptr<relay_template const> const& candidate, hash_list const& txids) {
    auto const now = std::chrono::steady_clock::now();
    if (now - state.last_offer < template_offer_interval
            || (state.outgoing && state.outgoing->parent == candidate->parent
                && state.outgoing->count == candidate->count && state.outgoing->branch == candidate->branch
                && (state.template_acknowledged || now - state.last_offer < template_retry))) {
        return;
    }
    data_chunk bitmap(bitmap_size(state.offered.size()));
    hash_list unconfirmed;
    size_t slots = 0;
    for (auto const& txid : txids) {
        auto const found = state.acknowledged.find(txid);
        if (found != state.acknowledged.end()) {
            select(bitmap, found->second);
            slots = std::max(slots, size_t(found->second) + 1);
        } else {
            if (unconfirmed.size() == max_template_unconfirmed) {
                return;
            }
            unconfirmed.push_back(txid);
        }
    }

    encoder offer(template_offer);
    offer.number(candidate->id);
    offer.bytes(candidate->parent);
    offer.number(static_cast<uint32_t>(txids.size()));
    offer.number(state.offered_generation);
    offer.number(static_cast<uint32_t>(slots));
    offer.bytes(byte_span(bitmap).first(bitmap_size(slots)));
    for (auto const& txid : unconfirmed) {
        offer.bytes(txid);
    }
    if (peer.try_send_data(std::move(offer).finish())) {
        state.outgoing = candidate;
        state.template_acknowledged = false;
        state.last_offer = now;
    }
}

void receive_template_offer(blockchain::block_chain& chain, network::peer_session& peer,
    relay_peer& state, byte_reader& reader) {
    auto const now = std::chrono::steady_clock::now();
    if (now < state.next_incoming_offer) {
        return;
    }
    state.next_incoming_offer = now + template_offer_interval;
    auto const id = reader.read_little_endian<uint64_t>();
    auto const parent = reader.read_array<hash_size>();
    auto const count = reader.read_little_endian<uint32_t>();
    auto const generation = reader.read_little_endian<uint64_t>();
    auto const slots = reader.read_little_endian<uint32_t>();
    auto const view = chain.chain_view();
    if (!id || !parent || !count || *count == 0 || *count > max_relay_template_transactions
            || !generation || !slots || *slots > state.retained.size()
            || (*slots != 0 && state.retained_generation != *generation)
            || !view || view->tip_hash != *parent) {
        return;
    }
    auto const bitmap = reader.read_bytes(bitmap_size(*slots));
    if (!bitmap || !valid_bitmap(*bitmap, *slots)) {
        return;
    }

    std::vector<transaction_const_ptr> transactions;
    transactions.reserve(*count);
    size_t bytes = 0;
    auto pin = [&](transaction_const_ptr const& tx) {
        if (!tx || transactions.size() == *count || tx->is_coinbase()) {
            return false;
        }
        auto const size = tx->serialized_size(true);
        if (size > max_retained_bytes - bytes) {
            return false;
        }
        bytes += size;
        transactions.push_back(tx);
        return true;
    };
    for (size_t slot = 0; slot < *slots; ++slot) {
        if (selected(*bitmap, slot) && !pin(state.retained[slot])) {
            return;
        }
    }
    auto const unconfirmed = *count - transactions.size();
    if (unconfirmed > max_template_unconfirmed || reader.remaining_size() != unconfirmed * hash_size) {
        return;
    }
    for (size_t i = 0; i < unconfirmed; ++i) {
        auto const txid = *reader.read_array<hash_size>();
        auto const entry = chain.get_mempool_transaction(txid);
        if (!entry || !pin(entry->tx)) {
            return;
        }
    }

    std::ranges::sort(transactions, [](auto const& left, auto const& right) {
        auto const& a = left->hash();
        auto const& b = right->hash();
        return std::lexicographical_compare(a.rbegin(), a.rend(), b.rbegin(), b.rend());
    });
    if (std::ranges::adjacent_find(transactions, [](auto const& a, auto const& b) {
            return a->hash() == b->hash();
        }) != transactions.end()) {
        return;
    }

    auto branch = mining::coinbase_merkle_branch(transactions);
    encoder ack(template_ack);
    ack.number(*id);
    if (peer.try_send(std::move(ack).finish())) {
        state.incoming = relay_peer::incoming_template{
            {*id, *parent, *count, std::move(branch)}, std::move(transactions)};
        spdlog::debug("[shared inventory] Prepared template {} with {} transactions from [{}]",
            *id, *count, peer.authority());
    }
}

bool matches_template(relay_template const& work, header const& solved, transaction const& coinbase) {
    if (work.parent != solved.previous_block_hash()) {
        return false;
    }
    auto root = coinbase.hash();
    for (auto const& sibling : work.branch) {
        root = sha256_hash(sha256_hash(root, sibling));
    }
    return root == solved.merkle();
}

::asio::awaitable<bool> receive_template_block(blockchain::block_chain& chain, relay_peer& state,
    header const& solved, byte_reader& reader) {
    auto const id = reader.read_little_endian<uint64_t>();
    auto coinbase = transaction::from_data(reader);
    if (!id || !state.incoming || state.incoming->announcement.id != *id
            || !coinbase || !coinbase->is_coinbase() || reader.remaining_size() != 0
            || !matches_template(state.incoming->announcement, solved, *coinbase)) {
        co_return false;
    }

    auto const rebuilt = std::make_shared<block const>(
        mining::assemble_block(solved, *coinbase, state.incoming->transactions));
    auto const hash = rebuilt->hash();
    state.received_template_tip = hash;
    auto const result = co_await chain.submit_block(rebuilt);
    if (!result.error || result.error == error::duplicate_block) {
        if (state.incoming && state.incoming->announcement.id == *id) {
            state.incoming.reset();
        }
        co_return true;
    }
    state.received_template_tip.reset();
    co_return false;
}

void acknowledge_offer(blockchain::block_chain& chain, network::peer_session& peer,
    relay_peer& state, byte_reader& reader) {
    auto const generation = reader.read_little_endian<uint64_t>();
    auto const offset = reader.read_little_endian<uint32_t>();
    auto const count = reader.read_little_endian<uint32_t>();
    if (!generation || !offset || !count || *count == 0 || *count > relay_inventory_batch_size
            || *offset > max_inventory_slots - *count
            || reader.remaining_size() != size_t(*count) * hash_size) {
        return;
    }
    if (state.retained_generation != *generation) {
        if (*offset != 0) {
            return;
        }
        state.retained_generation = *generation;
        state.retained.clear();
        state.awaiting_body.clear();
        state.retained_bytes = 0;
    }
    if (*offset != state.retained.size()) {
        return;
    }

    data_chunk accepted(bitmap_size(*count));
    for (size_t index = 0; index < *count; ++index) {
        auto const txid = reader.read_array<hash_size>();
        auto const entry = chain.get_mempool_transaction(*txid);
        if (entry && entry->size <= max_retained_bytes - state.retained_bytes) {
            state.retained.push_back(entry->tx);
            state.retained_bytes += entry->size;
            select(accepted, index);
        } else {
            state.awaiting_body.insert_or_assign(*txid, static_cast<uint32_t>(state.retained.size()));
            state.retained.push_back(nullptr);
        }
    }

    encoder reply(inventory_ack);
    reply.number(*generation);
    reply.number(*offset);
    reply.number(*count);
    reply.bytes(accepted);
    (void)peer.try_send(std::move(reply).finish());
}

void record_ack(relay_peer& state, byte_reader& reader) {
    auto const generation = reader.read_little_endian<uint64_t>();
    auto const offset = reader.read_little_endian<uint32_t>();
    auto const count = reader.read_little_endian<uint32_t>();
    if (!generation || *generation != state.offered_generation || !offset || !count
            || *count > relay_inventory_batch_size || *offset > state.offered.size()
            || *count > state.offered.size() - *offset) {
        return;
    }
    auto const bitmap = reader.read_bytes(bitmap_size(*count));
    if (!bitmap || reader.remaining_size() != 0 || !valid_bitmap(*bitmap, *count)) {
        return;
    }
    for (uint32_t index = 0; index < *count; ++index) {
        if (selected(*bitmap, index)) {
            auto const slot = *offset + index;
            state.acknowledged.insert_or_assign(state.offered[slot], slot);
        }
    }
}

std::optional<transaction::list> reconstruct(relay_peer const& state, byte_reader& reader,
    uint32_t count) {
    auto const generation = reader.read_little_endian<uint64_t>();
    auto const slots = reader.read_little_endian<uint32_t>();
    auto const inline_count = reader.read_little_endian<uint32_t>();
    if (!generation || state.retained_generation != *generation || !slots
            || *slots > state.retained.size() || !inline_count || *inline_count == 0
            || *inline_count > count) {
        return std::nullopt;
    }
    auto const mode = reader.read_byte();
    if (!mode) {
        return std::nullopt;
    }
    auto const selected_count = count - *inline_count;
    std::vector<uint32_t> positions;
    positions.reserve(selected_count);
    if (*mode == bitmap_selection) {
        auto const bitmap = reader.read_bytes(bitmap_size(*slots));
        if (!bitmap || !valid_bitmap(*bitmap, *slots)) {
            return std::nullopt;
        }
        for (uint32_t i = 0; i < *slots; ++i) {
            if (selected(*bitmap, i)) {
                if (positions.size() == selected_count) {
                    return std::nullopt;
                }
                positions.push_back(i);
            }
        }
        if (positions.size() != selected_count) {
            return std::nullopt;
        }
    } else if (*mode == gap_selection) {
        uint32_t next = 0;
        for (size_t i = 0; i < selected_count; ++i) {
            auto const delta = reader.read_variable_little_endian();
            if (!delta || next >= *slots || *delta >= *slots - next) {
                return std::nullopt;
            }
            auto const index = next + static_cast<uint32_t>(*delta);
            positions.push_back(index);
            next = index + 1;
        }
    } else {
        return std::nullopt;
    }
    if (*inline_count > reader.remaining_size() / 10) {
        return std::nullopt;
    }

    transaction::list transactions;
    transactions.reserve(count);
    for (size_t index = 0; index < *inline_count; ++index) {
        auto tx = transaction::from_data(reader);
        if (!tx) {
            return std::nullopt;
        }
        transactions.push_back(std::move(*tx));
    }
    if (reader.remaining_size() != 0) {
        return std::nullopt;
    }
    for (auto const index : positions) {
        if (!state.retained[index]) {
            return std::nullopt;
        }
        transactions.push_back(*state.retained[index]);
    }
    return transactions;
}

} // namespace

void acknowledge_relay_admissions(network::peer_session& peer,
    std::span<blockchain::mempool_entry const> entries) {
    auto const& handle = peer.experimental_relay();
    if (!handle || !handle->negotiated || !handle->retained_generation || handle->awaiting_body.empty()) {
        return;
    }
    auto& state = *handle;
    std::vector<uint32_t> slots;
    for (auto const& entry : entries) {
        auto const pending = state.awaiting_body.find(entry.tx->hash());
        if (pending == state.awaiting_body.end()
                || entry.size > max_retained_bytes - state.retained_bytes) {
            continue;
        }
        auto const slot = pending->second;
        state.retained[slot] = entry.tx;
        state.retained_bytes += entry.size;
        state.awaiting_body.erase(pending);
        slots.push_back(slot);
    }
    std::ranges::sort(slots);
    for (auto first = slots.begin(); first != slots.end();) {
        auto const offset = *first;
        auto const last = std::lower_bound(first, slots.end(), offset + relay_inventory_batch_size);
        auto const count = *(last - 1) - offset + 1;
        data_chunk bitmap(bitmap_size(count));
        for (auto cursor = first; cursor != last; ++cursor) {
            select(bitmap, *cursor - offset);
        }
        encoder reply(inventory_ack);
        reply.number(*state.retained_generation);
        reply.number(offset);
        reply.number(count);
        reply.bytes(bitmap);
        if (!peer.try_send(std::move(reply).finish())) {
            return;
        }
        first = last;
    }
}

bool relay_inventory_negotiated(network::peer_session& peer) {
    auto const& state = peer.experimental_relay();
    return state && state->negotiated && peer.prefers_compact_blocks();
}

bool offer_relay_inventory(network::peer_session& peer, std::span<hash_digest const> txids) {
    if (!relay_inventory_negotiated(peer) || txids.empty() || txids.size() > relay_inventory_batch_size) {
        return false;
    }
    auto& state = *peer.experimental_relay();
    auto const reset = txids.size() > max_inventory_slots - state.offered.size();
    auto const generation = reset ? pseudo_random::generate<uint64_t>() : state.offered_generation;
    auto const offset = reset ? 0u : static_cast<uint32_t>(state.offered.size());
    encoder offer(inventory_offer);
    offer.number(generation);
    offer.number(offset);
    offer.number(static_cast<uint32_t>(txids.size()));
    for (auto const& txid : txids) {
        offer.bytes(txid);
    }
    if (peer.try_send(std::move(offer).finish())) {
        if (reset) {
            state.offered_generation = generation;
            state.offered.clear();
            state.acknowledged.clear();
        }
        state.offered.insert(state.offered.end(), txids.begin(), txids.end());
        return true;
    }
    return false;
}

hash_list transactions_in_relay_offer(network::peer_session& peer, network::raw_message const& raw) {
    auto const& handle = peer.experimental_relay();
    if (!handle || raw.heading.command() != relay_command::command) {
        return {};
    }
    if (raw.payload == relay_hello().payload) {
        handle->negotiated = true;
        return {};
    }
    if (raw.payload == template_relay_hello().payload) {
        handle->templates_negotiated = handle->templates_enabled && handle->negotiated;
        return {};
    }
    if (!handle->negotiated) {
        return {};
    }
    byte_reader reader(raw.payload);
    if (reader.read_byte() != inventory_offer || !reader.skip(sizeof(uint64_t) + sizeof(uint32_t))) {
        return {};
    }
    auto const count = reader.read_little_endian<uint32_t>();
    if (!count || *count > relay_inventory_batch_size || reader.remaining_size() != size_t(*count) * hash_size) {
        return {};
    }
    hash_list txids;
    txids.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        txids.push_back(*reader.read_array<hash_size>());
    }
    return txids;
}

relay_command begin_relay_negotiation(network::peer_session& peer, bool templates) {
    auto state = std::make_shared<relay_peer>();
    state->templates_enabled = templates;
    peer.experimental_relay() = std::move(state);
    return relay_hello();
}

::asio::awaitable<void> preannounce_relay_template(p2p_node& network, relay_template_job const& job) {
    auto peers = co_await network.peers().all();
    if (peers.empty()) {
        co_return;
    }
    auto const candidate = std::make_shared<relay_template const>(relay_template{
        pseudo_random::generate<uint64_t>(), job.parent, job.transactions.size(),
        mining::coinbase_merkle_branch(job.transactions)});
    hash_list txids;
    txids.reserve(job.transactions.size());
    for (auto const& tx : job.transactions) {
        txids.push_back(tx->hash());
    }
    for (auto const& peer : peers) {
        co_await ::asio::co_spawn(peer->get_executor(), [&]() -> ::asio::awaitable<void> {
            auto const& state = peer->experimental_relay();
            if (!peer->stopped() && state && state->templates_negotiated && relay_inventory_negotiated(*peer)) {
                send_template_offer(*peer, *state, candidate, txids);
            }
            co_return;
        }, ::asio::use_awaitable);
    }
}

void register_experimental_relay(p2p_node& network, blockchain::block_chain& chain) {
    network.register_served_message_handler<relay_command>(
        [&network, &chain](network::peer_session& peer, relay_command const& packet)
            -> ::asio::awaitable<message_result> {
            auto const& handle = peer.experimental_relay();
            if (!handle) {
                co_return message_result::handled;
            }
            if (!handle->negotiated) {
                co_return message_result::handled;
            }
            auto& state = *handle;
            byte_reader reader(packet.payload);
            switch (*reader.read_byte()) {
                case inventory_offer:
                    acknowledge_offer(chain, peer, state, reader);
                    break;
                case inventory_ack:
                    record_ack(state, reader);
                    break;
                case template_offer:
                    if (state.templates_negotiated) {
                        receive_template_offer(chain, peer, state, reader);
                    }
                    break;
                case template_ack: {
                    auto const id = reader.read_little_endian<uint64_t>();
                    if (state.templates_negotiated && id && reader.remaining_size() == 0
                            && state.outgoing && state.outgoing->id == *id) {
                        state.template_acknowledged = true;
                        spdlog::debug("[shared inventory] Peer [{}] acknowledged template {}", peer.authority(), *id);
                    }
                    break;
                }
                case template_block: {
                    if (!state.templates_negotiated) {
                        break;
                    }
                    auto const candidate = header::from_data(reader);
                    if (candidate) {
                        auto const use_compact = usable_header(chain, *candidate);
                        if (!use_compact || !co_await receive_template_block(chain, state, *candidate, reader)) {
                            co_await fallback(network, peer, *candidate, use_compact);
                        }
                    }
                    break;
                }
                case block_announcement: {
                    auto const candidate = header::from_data(reader);
                    if (!candidate) {
                        break;
                    }
                    auto const count = reader.read_little_endian<uint32_t>();
                    auto const use_compact = usable_header(chain, *candidate);
                    if (count && *count > 0 && *count <= max_inventory_slots && use_compact) {
                        auto transactions = reconstruct(state, reader, *count);
                        if (transactions && co_await connect_block(chain, *candidate,
                                std::move(*transactions), *count)) {
                            spdlog::debug("[shared inventory] Reconstructed tip from [{}]", peer.authority());
                            break;
                        }
                    }
                    co_await fallback(network, peer, *candidate, use_compact);
                    break;
                }
            }
            co_return message_result::handled;
        });
}

::asio::awaitable<bool> announce_experimental_block(blockchain::block_chain& chain,
    network::peer_session& peer, hash_digest const& tip) {
    auto const& handle = peer.experimental_relay();
    if (!handle || !handle->negotiated) {
        co_return false;
    }
    if (handle->received_template_tip == tip) {
        co_return true;
    }
    if (handle->acknowledged.empty() && !handle->template_acknowledged) {
        co_return false;
    }
    auto const stored = co_await chain.fetch_block(tip);
    if (!stored || stored->first->transactions().empty()) {
        co_return false;
    }
    auto const& transactions = stored->first->transactions();
    auto const& state = *handle;
    if (state.template_acknowledged && state.outgoing && state.outgoing->count == transactions.size() - 1
            && matches_template(*state.outgoing, stored->first->header(), transactions.front())) {
        encoder out(template_block);
        out.put(stored->first->header());
        out.number(state.outgoing->id);
        if (out.put(transactions.front()) && peer.try_send_data(std::move(out).finish())) {
            co_return true;
        }
    }
    if (state.acknowledged.empty() || transactions.size() > max_inventory_slots) {
        co_return false;
    }

    auto const short_ids = transactions.size() - 1;
    auto const short_ids_size = short_id_bytes * short_ids;
    // The common header and coinbase cancel out. BIP152 also sends its
    // nonce, two CompactSize counts and the coinbase's differential index.
    auto const compact_fields_size = 8 + infrastructure::message::variable_uint_size(short_ids) + 2;
    auto const payload_budget = compact_fields_size + short_ids_size + extra_bytes_over_compact;
    size_t body_size = shared_fields_size;
    std::vector<uint32_t> positions;
    positions.reserve(short_ids);
    std::vector<transaction const*> inline_tx{&transactions.front()};
    uint32_t slots = 0;
    for (auto const& tx : std::span{transactions}.subspan(1)) {
        auto const found = state.acknowledged.find(tx.hash());
        if (found == state.acknowledged.end()) {
            auto const length = tx.serialized_size(true);
            if (length > payload_budget - body_size) {
                co_return false;
            }
            body_size += length;
            inline_tx.push_back(&tx);
        } else {
            slots = std::max(slots, found->second + 1);
            positions.push_back(found->second);
        }
    }
    if (positions.empty()) {
        co_return false;
    }

    auto const dense_size = bitmap_size(slots);
    // Each gap costs at least one byte. Dense inventories can build the
    // bitmap directly, without sorting the positions of all block entries.
    data_chunk gaps;
    if (positions.size() < dense_size) {
        std::ranges::sort(positions);
        gaps.reserve(positions.size());
        uint32_t next = 0;
        for (auto const position : positions) {
            auto const gap = position - next;
            next = position + 1;
            auto const start = gaps.size();
            gaps.resize(start + infrastructure::message::variable_uint_size(gap));
            byte_writer writer(std::span{gaps}.subspan(start));
            (void)writer.write_variable_little_endian(gap);
            if (gaps.size() >= dense_size) {
                break;
            }
        }
    }
    bool const use_gaps = !gaps.empty() && gaps.size() < dense_size;
    auto const selection_size = use_gaps ? gaps.size() : dense_size;
    if (selection_size + shared_fields_size > short_ids_size + compact_fields_size
            || selection_size > payload_budget - body_size) {
        co_return false;
    }

    encoder out(block_announcement);
    out.put(stored->first->header());
    out.number(static_cast<uint32_t>(transactions.size()));
    out.number(state.offered_generation);
    out.number(slots);
    out.number(static_cast<uint32_t>(inline_tx.size()));
    out.number(use_gaps ? gap_selection : bitmap_selection);
    if (use_gaps) {
        out.bytes(gaps);
    } else {
        data_chunk bitmap(dense_size);
        for (auto const index : positions) {
            select(bitmap, index);
        }
        out.bytes(bitmap);
    }
    for (auto const* tx : inline_tx) {
        if (!out.put(*tx)) {
            co_return false;
        }
    }
    auto const message = std::move(out).finish();
    auto const ec = co_await peer.send_data(message);
    if (!ec) {
        spdlog::debug("[shared inventory] Sent {} bytes with {} inline transactions to [{}]",
            message.payload.size(), inline_tx.size(), peer.authority());
    }
    co_return !ec;
}

} // namespace kth::node::sync
