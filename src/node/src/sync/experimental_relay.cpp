// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/sync/experimental_relay.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <unordered_set>

#include <asio/as_tuple.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/this_coro.hpp>
#include <memory>
#include <unordered_map>

#include <kth/blockchain/interface/block_chain.hpp>
#include <kth/domain/chain/chain_state.hpp>
#include <kth/domain/message/block.hpp>
#include <kth/domain/message/header.hpp>
#include <kth/domain/message/get_data.hpp>
#include <kth/infrastructure/utility/pseudo_random.hpp>
#include <kth/infrastructure/math/sip_hash.hpp>
#include <kth/node/detail/header_ingest.hpp>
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
constexpr uint8_t pool_size_hint = 1;
constexpr uint8_t block_sketch = 2;
constexpr uint8_t request_transactions = 3;
constexpr uint8_t reply_transactions = 4;
constexpr size_t max_items = 200'000;
constexpr size_t max_repair = 4096;
constexpr size_t bloom_hashes = 7;
constexpr size_t partitions = 3;
constexpr size_t cell_size = sizeof(uint32_t) + 2 * sizeof(uint64_t);
constexpr size_t max_rows = max_items / partitions;
constexpr auto repair_timeout = std::chrono::milliseconds(1500);

using id_index = std::unordered_map<uint64_t, size_t, blockchain::salted_short_id_hasher>;
using candidates = std::unordered_map<uint64_t, hash_digest, blockchain::salted_short_id_hasher>;

struct cell {
    int32_t count{};
    uint64_t ids{};
    uint64_t checks{};
};

size_t bloom_size(size_t count) { return std::max<size_t>(1, (10 * count + 7) / 8); }

uint64_t mix(uint64_t id, uint64_t domain) {
    return sip_hasher(0x5ca7dcfdf6cf424bULL, domain).write(id).finalize();
}

uint64_t fingerprint(uint64_t nonce, hash_digest const& txid) {
    return sip_hash_uint256(nonce, 0x05908014503d0f3fULL, txid);
}

template <typename Test>
bool bloom_visit(uint64_t id, size_t bytes, Test test) {
    auto const first = mix(id, 1);
    auto const stride = mix(id, 2) | 1;
    auto const bits = bytes * 8;
    for (size_t i = 0; i < bloom_hashes; ++i) {
        auto const index = (first + stride * i) % bits;
        if (!test(index / 8, uint8_t(1u << (index % 8)))) {
            return false;
        }
    }
    return true;
}

std::array<size_t, partitions> indexes(uint64_t id, size_t rows) {
    return {mix(id, 3) % rows, rows + mix(id, 4) % rows, 2 * rows + mix(id, 5) % rows};
}

void apply(cell& value, uint64_t id, uint64_t check, int32_t direction) {
    value.count += direction;
    value.ids ^= id;
    value.checks ^= check;
}

bool singleton(cell const& value) {
    return value.count == 1 || value.count == -1;
}

struct difference {
    std::unordered_set<uint64_t, blockchain::salted_short_id_hasher> seen;
    std::vector<uint64_t> missing;
};

std::optional<difference> peel(std::vector<cell>& cells, size_t rows, candidates& local) {
    std::deque<size_t> pending;
    for (size_t i = 0; i < cells.size(); ++i) {
        if (singleton(cells[i])) {
            pending.push_back(i);
        }
    }

    difference result;
    while (!pending.empty()) {
        auto const at = pending.front();
        pending.pop_front();
        auto const value = cells[at];
        if (!singleton(value) || mix(value.ids, 6) != value.checks) {
            continue;
        }
        auto const locations = indexes(value.ids, rows);
        if (std::ranges::find(locations, at) == locations.end()
                || result.seen.size() == cells.size() || !result.seen.insert(value.ids).second) {
            return std::nullopt;
        }
        if (value.count == 1) {
            if (local.contains(value.ids) || result.missing.size() == max_repair) {
                return std::nullopt;
            }
            result.missing.push_back(value.ids);
        } else if (local.erase(value.ids) != 1) {
            return std::nullopt;
        }
        for (auto const location : locations) {
            auto& target = cells[location];
            apply(target, value.ids, value.checks, -value.count);
            if (singleton(target)) {
                pending.push_back(location);
            }
        }
    }
    if (std::ranges::any_of(cells, [](cell const& c) { return c.count || c.ids || c.checks; })) {
        return std::nullopt;
    }
    std::ranges::sort(result.missing);
    return result;
}

struct reconstruction {
    transaction::list transactions;
    std::vector<uint64_t> missing;
};

std::optional<reconstruction> decode_sketch(blockchain::block_chain& chain, byte_reader& reader,
    uint32_t count, uint64_t nonce) {
    auto coinbase = transaction::from_data(reader);
    if (!coinbase) {
        return std::nullopt;
    }
    auto const bloom = reader.read_bytes(bloom_size(count - 1));
    auto const rows = reader.read_little_endian<uint32_t>();
    if (!bloom || !rows || *rows == 0 || *rows > max_rows
            || reader.remaining_size() != size_t(*rows) * partitions * cell_size) {
        return std::nullopt;
    }
    std::vector<cell> cells(size_t(*rows) * partitions);
    for (auto& value : cells) {
        auto const amount = *reader.read_little_endian<uint32_t>();
        if (amount >= count) {
            return std::nullopt;
        }
        value = {static_cast<int32_t>(amount), *reader.read_little_endian<uint64_t>(),
            *reader.read_little_endian<uint64_t>()};
    }

    auto const txids = chain.get_mempool_txids();
    if (txids.size() > max_items) {
        return std::nullopt;
    }
    candidates local;
    for (auto const& txid : txids) {
        auto const id = fingerprint(nonce, txid);
        if (!bloom_visit(id, bloom->size(),
                [&](size_t byte, uint8_t mask) { return ((*bloom)[byte] & mask) != 0; })) {
            continue;
        }
        if (!local.emplace(id, txid).second) {
            return std::nullopt;
        }
        auto const check = mix(id, 6);
        for (auto const location : indexes(id, *rows)) {
            apply(cells[location], id, check, -1);
        }
    }

    auto diff = peel(cells, *rows, local);
    if (!diff || local.size() + diff->missing.size() + 1 != count) {
        return std::nullopt;
    }
    transaction::list transactions;
    transactions.reserve(count);
    transactions.push_back(std::move(*coinbase));
    for (auto const& [id, txid] : local) {
        auto const entry = chain.get_mempool_transaction(txid);
        if (entry) {
            transactions.push_back(*entry->tx);
        } else {
            // Eviction between the snapshot and lookup becomes an ordinary miss.
            diff->missing.push_back(id);
        }
    }
    if (diff->missing.size() > max_repair) {
        return std::nullopt;
    }
    std::ranges::sort(diff->missing);
    return reconstruction{std::move(transactions), std::move(diff->missing)};
}

using reply_channel = ::asio::experimental::select_channel<data_chunk>;

struct served_sketch {
    hash_digest hash;
    std::shared_ptr<block const> source;
    id_index transactions;
    std::chrono::steady_clock::time_point deadline;
};

} // namespace

struct relay_peer {
    bool negotiated{false};
    std::optional<uint32_t> peer_pool_size;
    std::optional<served_sketch> offered;
    std::optional<hash_digest> waiting_for;
    std::shared_ptr<reply_channel> reply;
};

namespace {

void repair_request(network::peer_session& peer, relay_peer& state,
    hash_digest const& hash, byte_reader& reader) {
    if (state.offered && state.offered->deadline <= std::chrono::steady_clock::now()) {
        state.offered.reset();
    }
    if (!state.offered || state.offered->hash != hash) {
        return;
    }
    auto const count = reader.read_little_endian<uint32_t>();
    if (!count || *count == 0 || *count > max_repair
            || reader.remaining_size() != size_t(*count) * sizeof(uint64_t)) {
        return;
    }
    std::vector<size_t> positions;
    positions.reserve(*count);
    std::optional<uint64_t> previous;
    for (size_t index = 0; index < *count; ++index) {
        auto const id = *reader.read_little_endian<uint64_t>();
        auto const found = state.offered->transactions.find(id);
        if ((previous && id <= *previous) || found == state.offered->transactions.end()) {
            return;
        }
        previous = id;
        positions.push_back(found->second);
    }
    // A valid request consumes the offer even if the peer's queue is full.
    auto offered = std::exchange(state.offered, std::nullopt);
    encoder out(reply_transactions);
    out.bytes(hash);
    out.number(*count);
    for (auto const position : positions) {
        if (!out.put(offered->source->transactions()[position])) {
            return;
        }
    }
    auto message = std::move(out).finish();
    (void)peer.try_send_data(repair_command{std::move(message.payload)});
}

::asio::awaitable<bool> resolve_missing(p2p_node& network, network::peer_session& peer,
    relay_peer& state, hash_digest const& hash, uint64_t nonce, reconstruction& pending) {
    if (pending.missing.empty()) {
        co_return true;
    }
    encoder request(request_transactions);
    request.bytes(hash);
    request.number(static_cast<uint32_t>(pending.missing.size()));
    for (auto const id : pending.missing) {
        request.number(id);
    }
    state.waiting_for = hash;
    auto reply = std::make_shared<reply_channel>(1);
    state.reply = reply;
    auto message = std::move(request).finish();
    if (!peer.try_send(repair_command{std::move(message.payload)})) {
        state.waiting_for.reset();
        state.reply.reset();
        co_return false;
    }

    auto executor = co_await ::asio::this_coro::executor;
    auto completion = co_await ::asio::experimental::make_select(
        ::asio::experimental::receive(*reply),
        ::asio::experimental::after(std::chrono::steady_clock::now() + repair_timeout)
    ).async_wait(executor, {}, network.stop_token(), ::asio::as_tuple(::asio::deferred));
    auto& [ec, selected] = completion;
    state.waiting_for.reset();
    state.reply.reset();
    if (ec || selected.index != 0) {
        co_return false;
    }

    byte_reader reader(*selected.value<0>());
    auto const count = reader.read_little_endian<uint32_t>();
    if (!count || *count != pending.missing.size()) {
        co_return false;
    }
    for (auto const id : pending.missing) {
        auto tx = transaction::from_data(reader);
        if (!tx || fingerprint(nonce, tx->hash()) != id) {
            co_return false;
        }
        pending.transactions.push_back(std::move(*tx));
    }
    co_return reader.remaining_size() == 0;
}

} // namespace

relay_command begin_relay_negotiation(network::peer_session& peer) {
    peer.experimental_relay() = std::make_shared<relay_peer>();
    return relay_hello();
}

void register_experimental_relay(p2p_node& network, blockchain::block_chain& chain) {
    network.register_message_handler<repair_command>(
        [](network::peer_session& peer, repair_command const& packet) -> ::asio::awaitable<message_result> {
            auto const& handle = peer.experimental_relay();
            if (!handle) {
                co_return message_result::handled;
            }
            byte_reader reader(packet.payload);
            auto const kind = *reader.read_byte();
            auto const hash = reader.read_array<hash_size>();
            if (hash && kind == request_transactions) {
                repair_request(peer, *handle, *hash, reader);
            } else if (hash && kind == reply_transactions && handle->waiting_for == *hash && handle->reply) {
                auto const contents = *reader.read_remaining_bytes();
                (void)handle->reply->try_send(data_chunk(contents.begin(), contents.end()));
            }
            co_return message_result::handled;
        });
    network.register_served_message_handler<relay_command>(
        [&network, &chain](network::peer_session& peer, relay_command const& packet)
            -> ::asio::awaitable<message_result> {
            auto const& handle = peer.experimental_relay();
            if (!handle) {
                co_return message_result::handled;
            }
            if (packet.payload == relay_hello().payload) {
                if (!handle->negotiated) {
                    handle->negotiated = true;
                    encoder hint(pool_size_hint);
                    auto const count = chain.get_mempool_info().size;
                    hint.number(static_cast<uint32_t>(std::min<size_t>(count, max_items)));
                    (void)peer.try_send(std::move(hint).finish());
                }
                co_return message_result::handled;
            }
            if (!handle->negotiated) {
                co_return message_result::handled;
            }
            auto& state = *handle;
            byte_reader reader(packet.payload);
            auto const kind = *reader.read_byte();
            if (kind == pool_size_hint) {
                auto const count = reader.read_little_endian<uint32_t>();
                if (count && *count <= max_items && reader.remaining_size() == 0) {
                    state.peer_pool_size = *count;
                }
            } else if (kind == block_sketch) {
                auto const candidate = header::from_data(reader);
                if (!candidate) {
                    co_return message_result::handled;
                }
                auto const nonce = reader.read_little_endian<uint64_t>();
                auto const count = reader.read_little_endian<uint32_t>();
                auto const use_compact = usable_header(chain, *candidate);
                if (nonce && count && *count > 0 && *count <= max_items && use_compact) {
                    auto pending = decode_sketch(chain, reader, *count, *nonce);
                    auto const hash = domain::chain::hash(*candidate);
                    if (pending && co_await resolve_missing(network, peer, state, hash, *nonce, *pending)
                            && co_await connect_block(chain, *candidate,
                                std::move(pending->transactions), *count)) {
                        spdlog::debug("[graphene] Reconstructed tip from [{}]", peer.authority());
                        co_return message_result::handled;
                    }
                }
                co_await fallback(network, peer, *candidate, use_compact);
            }
            co_return message_result::handled;
        });
}

::asio::awaitable<bool> announce_experimental_block(blockchain::block_chain& chain,
    network::peer_session& peer, hash_digest const& tip) {
    auto const& handle = peer.experimental_relay();
    if (!handle || !handle->negotiated || !handle->peer_pool_size) {
        co_return false;
    }
    handle->offered.reset();
    auto const stored = co_await chain.fetch_block(tip);
    if (!stored || stored->first->transactions().empty()) {
        co_return false;
    }
    auto const& transactions = stored->first->transactions();
    auto const count = transactions.size() - 1;
    if (count > max_items - 1) {
        co_return false;
    }
    // Budget for a 2% shortfall and a 1% false-positive rate in the remaining
    // mempool, with a bias toward BIP152 when the prediction is expensive.
    auto const missing = std::max<size_t>(16, count / 50);
    auto const pool = size_t(*handle->peer_pool_size);
    auto const extras = pool + missing > count ? (pool + missing - count) / 100 : 0;
    auto const rows = std::min(max_rows, (2 * (missing + extras) + 2) / partitions);
    if (bloom_size(count) + partitions * rows * cell_size >= 6 * count) {
        co_return false;
    }

    auto const nonce = pseudo_random::generate<uint64_t>();
    data_chunk bloom(bloom_size(count));
    std::vector<cell> cells(partitions * rows);
    id_index by_id;
    by_id.reserve(count);
    for (size_t index = 1; index < transactions.size(); ++index) {
        auto const id = fingerprint(nonce, transactions[index].hash());
        if (!by_id.emplace(id, index).second) {
            co_return false;
        }
        bloom_visit(id, bloom.size(), [&](size_t byte, uint8_t mask) {
            bloom[byte] |= mask;
            return true;
        });
        auto const check = mix(id, 6);
        for (auto const location : indexes(id, rows)) {
            apply(cells[location], id, check, 1);
        }
    }

    encoder out(block_sketch);
    out.put(stored->first->header());
    out.number(nonce);
    out.number(static_cast<uint32_t>(transactions.size()));
    if (!out.put(transactions.front())) {
        co_return false;
    }
    out.bytes(bloom);
    out.number(static_cast<uint32_t>(rows));
    for (auto const& value : cells) {
        out.number(static_cast<uint32_t>(value.count));
        out.number(value.ids);
        out.number(value.checks);
    }
    auto const packet = std::move(out).finish();
    if (packet.payload.size() > relay_max_payload) {
        co_return false;
    }
    handle->offered = served_sketch{tip, stored->first, std::move(by_id),
        std::chrono::steady_clock::now() + std::chrono::seconds(5)};
    if (auto const ec = co_await peer.send_data(packet); ec) {
        handle->offered.reset();
        co_return false;
    }
    spdlog::debug("[graphene] Sent {} sketch bytes to [{}]", packet.payload.size(), peer.authority());
    co_return true;
}

} // namespace kth::node::sync
