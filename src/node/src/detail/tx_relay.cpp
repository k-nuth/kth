// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/node/detail/tx_relay.hpp>

#include <algorithm>
#include <tuple>
#include <utility>

#include <asio/as_tuple.hpp>
#include <asio/error.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/this_coro.hpp>
#include <spdlog/spdlog.h>

#include <kth/domain/message/get_data.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/utility/pseudo_random.hpp>

namespace kth::node::detail {

// =============================================================================
// tx_request_tracker
// =============================================================================

namespace {

// Leave room for another source even if the first one stops answering.
constexpr size_t max_peer_reservations = tx_waiting_capacity / 2;

// Share the space left after actual deliveries. Allow one last slot so
// inbound-only traffic can still progress as the waiting room drains.
constexpr size_t max_inbound_reservations(size_t slots) {
    return slots == 1 ? 1 : slots / 2;
}

} // namespace

void tx_request_tracker::connected(uint64_t peer, bool outbound) {
    peers_[peer].outbound = outbound;
}

bool tx_request_tracker::announced(uint64_t peer, bool preferred, hash_digest const& txid,
                                   time_point now) {
    auto& counts = peers_[peer];
    if (counts.txids.size() >= max_peer_announcements || counts.txids.contains(txid)) {
        return false;
    }

    auto delay = time_point::duration::zero();
    if ( ! preferred) {
        delay += nonpreferred_delay;
    }
    if (counts.in_flight >= max_peer_in_flight) {
        delay += overloaded_delay;
    }

    counts.txids.insert(txid);
    entries_[txid].announcements.push_back(
        {peer, preferred, now + delay, sequence_++, status::candidate});
    settle(txid);
    return true;
}

void tx_request_tracker::not_found(uint64_t peer, hash_digest const& txid) {
    complete(peer, txid);
}

void tx_request_tracker::received(uint64_t peer, hash_digest const& txid) {
    complete(peer, txid);
}

void tx_request_tracker::hold(hash_digest const& txid) {
    auto& item = entries_[txid];
    unschedule(item, txid);
    item.reserved_until.reset();
    item.held = true;
    for (auto& announced : item.announcements) {
        complete(announced, txid);
    }
}

bool tx_request_tracker::held(hash_digest const& txid) const {
    auto const it = entries_.find(txid);
    return it != entries_.end() && it->second.held;
}

void tx_request_tracker::forget(hash_digest const& txid) {
    auto const it = entries_.find(txid);
    if (it == entries_.end()) {
        return;
    }
    drop(txid, it->second);
}

void tx_request_tracker::disconnected(uint64_t peer) {
    auto const it = peers_.find(peer);
    if (it == peers_.end()) {
        return;
    }
    auto const txids = std::move(it->second.txids);
    peers_.erase(it);

    for (auto const& txid : txids) {
        auto const found = entries_.find(txid);
        if (found == entries_.end()) {
            continue;
        }
        std::erase_if(found->second.announcements, [peer](announcement const& item) {
            return item.peer == peer;
        });
        settle(txid);
    }
}

void tx_request_tracker::expire_reservations(time_point now) {
    // The schedule also contains early failovers. Leave them to dispatch.
    auto it = reserved_.begin();
    while (it != reserved_.end() && it->first <= now) {
        auto const txid = it++->second;
        auto& item = entries_.at(txid);
        if (*item.reserved_until <= now) {
            unschedule(item, txid);
            item.reserved_until.reset();
            settle(txid);
        }
    }
}

tx_request_tracker::due tx_request_tracker::take_requests(time_point now, size_t slots) {
    boost::unordered_flat_map<uint64_t, hash_list> chosen;
    boost::unordered_flat_map<uint64_t, hash_list> overdue;

    while (true) {
        auto const timeout = ! late_.empty() && late_.begin()->first <= now;
        auto const retry = ! reserved_.empty() && reserved_.begin()->first <= now;
        auto const& fresh = next_candidates(slots);
        if ( ! timeout && ! retry && (reserved_.size() >= slots || fresh.empty()
                                      || fresh.begin()->first > now)) {
            break;
        }
        auto const& pending = timeout ? late_ : (retry ? reserved_ : fresh);
        auto const txid = pending.begin()->second;
        auto& item = entries_.at(txid);
        unschedule(item, txid);

        // A reservation expires independently of the peer's request. Leave
        // the request in flight, with its original deadline and peer limit.
        if (item.reserved_until && *item.reserved_until <= now) {
            item.reserved_until.reset();
            settle(txid);
            continue;
        }
        if (timeout) {
            for (auto& announced : item.announcements) {
                if (announced.state == status::requested) {
                    complete(announced, txid);
                    overdue[announced.peer].push_back(txid);
                    break;
                }
            }
            // A fallback after expiry needs fresh space. Even with no space
            // left, this deadline must be consumed exactly once.
            settle(txid);
            continue;
        }
        if ( ! item.held) {
            // The best due candidate: preferred first, then the earliest, then
            // the first to announce.
            announcement* best = nullptr;
            for (auto& candidate : item.announcements) {
                if (candidate.state != status::candidate || candidate.at > now) {
                    continue;
                }
                auto const source = peers_.find(candidate.peer);
                if (source == peers_.end()) {
                    candidate.state = status::completed;
                    continue;
                }
                // Check failovers too. An outbound reservation cannot be
                // transferred to a full inbound group.
                if ( ! source->second.outbound && inbound_reserved_ >= max_inbound_reservations(slots)) {
                    continue;
                }
                if (source->second.in_flight >= max_peer_reservations) {
                    candidate.state = status::deferred;
                    source->second.deferred.emplace(candidate.at, txid);
                    continue;
                }
                if (best == nullptr
                    || std::tuple( ! candidate.preferred, candidate.at, candidate.sequence)
                     < std::tuple( ! best->preferred, best->at, best->sequence)) {
                    best = &candidate;
                }
            }
            if (best != nullptr) {
                // Other announcers are now backups for this reservation.
                for (auto& other : item.announcements) {
                    if (other.state == status::candidate && &other != best) {
                        // This backup did not consume its free slot.
                        auto const source = peers_.find(other.peer);
                        if (source != peers_.end()) {
                            promote_next(other.peer, source->second);
                        }
                    } else if (other.state == status::deferred) {
                        auto const source = peers_.find(other.peer);
                        if (source == peers_.end()) {
                            other.state = status::completed;
                            continue;
                        }
                        source->second.deferred.erase({other.at, txid});
                        other.state = status::candidate;
                    }
                }
                if ( ! item.reserved_until) {
                    item.reserved_until = now + reservation_interval;
                }
                best->state = status::requested;
                best->at = now + request_interval;
                auto& asked_peer = peers_[best->peer];
                item.inbound_reservation = ! asked_peer.outbound;
                ++asked_peer.in_flight;
                asked_peer.unsent.insert(txid);
                chosen[best->peer].push_back(txid);
            } else {
                // No eligible backup. Requeue by direction without holding
                // a slot that another outbound request could use.
                item.reserved_until.reset();
            }
        }
        settle(txid);
    }

    due out;
    out.asked.reserve(chosen.size());
    for (auto& [peer, txids] : chosen) {
        out.asked.push_back({peer, std::move(txids)});
    }
    for (auto& [peer, txids] : overdue) {
        out.expired.push_back({peer, std::move(txids)});
    }
    return out;
}

bool tx_request_tracker::park(uint64_t peer, hash_digest const& txid, time_point retry_at) {
    auto& counts = peers_[peer];
    auto& item = entries_[txid];
    auto it = std::ranges::find_if(item.announcements, [peer](announcement const& a) {
        return a.peer == peer;
    });
    if (it == item.announcements.end()) {
        if (counts.txids.size() >= max_peer_announcements) {
            settle(txid);
            return false;
        }
        counts.txids.insert(txid);
        item.announcements.push_back({peer, false, retry_at, sequence_++, status::candidate});
    } else {
        complete(*it, txid);
        it->state = status::candidate;
        it->at = retry_at;
    }
    settle(txid);
    return true;
}

bool tx_request_tracker::reserved(hash_digest const& txid) const {
    auto const it = entries_.find(txid);
    return it != entries_.end() && it->second.reserved_until.has_value();
}

hash_list tx_request_tracker::take_unsent(uint64_t peer, size_t count) {
    hash_list out;
    auto const it = peers_.find(peer);
    if (it == peers_.end()) {
        return out;
    }
    auto& unsent = it->second.unsent;
    for (auto txid = unsent.begin(); txid != unsent.end() && out.size() < count; ) {
        out.push_back(*txid);
        txid = unsent.erase(txid);
    }
    return out;
}

size_t tx_request_tracker::unsent(uint64_t peer) const {
    auto const it = peers_.find(peer);
    return it == peers_.end() ? 0 : it->second.unsent.size();
}

bool tx_request_tracker::requested_from(uint64_t peer, hash_digest const& txid) const {
    auto const it = entries_.find(txid);
    if (it == entries_.end()) {
        return false;
    }
    return std::ranges::any_of(it->second.announcements, [peer](announcement const& a) {
        return a.peer == peer && a.state == status::requested;
    });
}

std::optional<tx_request_tracker::time_point> tx_request_tracker::next_wakeup(size_t slots) const {
    std::optional<time_point> next;
    if ( ! reserved_.empty()) {
        next = reserved_.begin()->first;
    }
    if ( ! late_.empty() && ( ! next || late_.begin()->first < *next)) {
        next = late_.begin()->first;
    }
    auto const& fresh = next_candidates(slots);
    if (reserved_.size() < slots && ! fresh.empty()
        && ( ! next || fresh.begin()->first < *next)) {
        next = fresh.begin()->first;
    }
    return next;
}

size_t tx_request_tracker::in_flight(uint64_t peer) const {
    auto const it = peers_.find(peer);
    return it == peers_.end() ? 0 : it->second.in_flight;
}

size_t tx_request_tracker::announcements(uint64_t peer) const {
    auto const it = peers_.find(peer);
    return it == peers_.end() ? 0 : it->second.txids.size();
}

bool tx_request_tracker::tracking(hash_digest const& txid) const {
    return entries_.contains(txid);
}

void tx_request_tracker::complete(announcement& item, hash_digest const& txid) {
    auto const previous = std::exchange(item.state, status::completed);
    if (previous == status::completed) {
        return;
    }
    auto const found = peers_.find(item.peer);
    if (found == peers_.end()) {
        return;
    }
    auto& peer = found->second;
    if (previous == status::deferred) {
        peer.deferred.erase({item.at, txid});
        return;
    }
    if (previous == status::requested) {
        --peer.in_flight;
        peer.unsent.erase(txid);
    }

    // A promoted candidate may disappear before it can be requested.
    // Replace it too, or the last deferred id can lose its wakeup.
    promote_next(item.peer, peer);
}

void tx_request_tracker::promote_next(uint64_t peer, peer_state& state) {
    if (state.in_flight >= max_peer_reservations || state.deferred.empty()) {
        return;
    }
    auto const next = state.deferred.begin()->second;
    state.deferred.erase(state.deferred.begin());
    auto& waiting = entries_.at(next).announcements;
    std::ranges::find(waiting, peer, &announcement::peer)->state = status::candidate;
    settle(next);
}

void tx_request_tracker::complete(uint64_t peer, hash_digest const& txid) {
    auto const it = entries_.find(txid);
    if (it == entries_.end()) {
        return;
    }
    for (auto& item : it->second.announcements) {
        if (item.peer == peer) {
            complete(item, txid);
        }
    }
    settle(txid);
}

void tx_request_tracker::settle(hash_digest const& txid) {
    auto const it = entries_.find(txid);
    if (it == entries_.end()) {
        return;
    }
    auto& item = it->second;
    unschedule(item, txid);
    if (item.held) {
        return;
    }

    std::optional<time_point> when;
    std::optional<time_point> inbound;
    bool deferred = false;
    item.late = false;
    for (auto const& announced : item.announcements) {
        deferred = deferred || announced.state == status::deferred;
        if (announced.state == status::requested) {
            when = announced.at;
            inbound.reset();
            item.late = ! item.reserved_until;
            break;
        }
        if (announced.state != status::candidate) {
            continue;
        }
        auto const source = peers_.find(announced.peer);
        if (source == peers_.end()) {
            continue;
        }
        // Keep early failover on the original reservation. Otherwise index
        // both directions so an earlier inbound offer cannot hide a backup.
        auto& next = item.reserved_until || source->second.outbound ? when : inbound;
        if ( ! next || announced.at < *next) {
            next = announced.at;
        }
    }
    if (inbound) {
        item.inbound_at = inbound;
        inbound_.emplace(*inbound, txid);
    }
    if ( ! when) {
        if ( ! inbound && ! deferred) {
            drop(txid, item);
        }
        return;
    }
    if (item.reserved_until) {
        when = std::min(*when, *item.reserved_until);
        if (item.inbound_reservation) {
            ++inbound_reserved_;
        }
    }
    item.scheduled = *when;
    schedule_for(item).emplace(*when, txid);
}

tx_request_tracker::schedule const& tx_request_tracker::next_candidates(size_t slots) const {
    if (inbound_reserved_ < max_inbound_reservations(slots) && ! inbound_.empty()
        && (outbound_.empty() || *inbound_.begin() < *outbound_.begin())) {
        return inbound_;
    }
    return outbound_;
}

tx_request_tracker::schedule& tx_request_tracker::schedule_for(entry const& item) {
    if (item.reserved_until) {
        return reserved_;
    }
    return item.late ? late_ : outbound_;
}

void tx_request_tracker::unschedule(entry& item, hash_digest const& txid) {
    if (item.inbound_at) {
        inbound_.erase({*item.inbound_at, txid});
        item.inbound_at.reset();
    }
    if (item.scheduled) {
        if (item.reserved_until && item.inbound_reservation) {
            --inbound_reserved_;
        }
        schedule_for(item).erase({*item.scheduled, txid});
        item.scheduled.reset();
    }
}

void tx_request_tracker::drop(hash_digest const& txid, entry& item) {
    unschedule(item, txid);
    for (auto& announced : item.announcements) {
        complete(announced, txid);
        auto const it = peers_.find(announced.peer);
        if (it != peers_.end()) {
            it->second.txids.erase(txid);
        }
    }
    entries_.erase(txid);
}

// =============================================================================
// recent_rejects
// =============================================================================

void recent_rejects::insert(hash_digest const& txid) {
    if ( ! set_.insert(txid).second) {
        return;
    }
    order_.push_back(txid);
    if (order_.size() > capacity) {
        set_.erase(order_.front());
        order_.pop_front();
    }
}

bool recent_rejects::contains(hash_digest const& txid) const {
    return set_.contains(txid);
}

void recent_rejects::reset_for(hash_digest const& tip) {
    if (tip == tip_) {
        return;
    }
    tip_ = tip;
    set_.clear();
    order_.clear();
}

// =============================================================================
// tx_orphanage
// =============================================================================

tx_orphanage::tx_orphanage(pick_fn pick)
    : pick_(std::move(pick))
{
    if ( ! pick_) {
        pick_ = [](size_t size) { return pseudo_random::generate<size_t>(0, size - 1); };
    }
}

bool tx_orphanage::add(domain::message::transaction::const_ptr tx, uint64_t peer, time_point now) {
    auto const txid = tx->hash();
    if (orphans_.contains(txid) || tx->serialized_size(true) > max_transaction_size) {
        return false;
    }
    for (auto const& input : tx->inputs()) {
        by_parent_[input.previous_output().hash()].insert(txid);
    }
    orphans_.emplace(txid, orphan{std::move(tx), peer, now + expire_time});
    evictable_.push_back(txid);

    sweep(now);
    while (evictable_.size() > capacity) {
        auto const victim = evictable_[pick_(evictable_.size())];
        erase(victim);
    }
    return true;
}

bool tx_orphanage::contains(hash_digest const& txid) const {
    return orphans_.contains(txid);
}

void tx_orphanage::parent_admitted(hash_digest const& parent) {
    auto const it = by_parent_.find(parent);
    if (it == by_parent_.end()) {
        return;
    }
    for (auto const& child : it->second) {
        auto& item = orphans_.at(child);
        if (item.status != state::waiting) {
            continue;
        }
        if (ready_.size() < capacity) {
            promote(child);
        } else {
            item.status = state::deferred;
            deferred_.push_back(child);
        }
    }
}

void tx_orphanage::remove_evictable(hash_digest const& txid) {
    auto const at = std::ranges::find(evictable_, txid);
    *at = evictable_.back();
    evictable_.pop_back();
}

void tx_orphanage::promote(hash_digest const& txid) {
    remove_evictable(txid);
    orphans_.at(txid).status = state::ready;
    ready_.push_back(txid);
}

std::optional<tx_admission> tx_orphanage::next_ready() const {
    if (ready_.empty()) {
        return std::nullopt;
    }
    auto const& item = orphans_.at(ready_.front());
    return tx_admission{item.tx, item.peer};
}

void tx_orphanage::erase(hash_digest const& txid) {
    auto const it = orphans_.find(txid);
    if (it == orphans_.end()) {
        return;
    }
    for (auto const& input : it->second.tx->inputs()) {
        auto const parent = by_parent_.find(input.previous_output().hash());
        if (parent == by_parent_.end()) {
            continue;
        }
        parent->second.erase(txid);
        if (parent->second.empty()) {
            by_parent_.erase(parent);
        }
    }
    if (it->second.status == state::ready) {
        std::erase(ready_, txid);
        if ( ! deferred_.empty()) {
            promote(deferred_.front());
            deferred_.pop_front();
        }
    } else {
        remove_evictable(txid);
        if (it->second.status == state::deferred) {
            std::erase(deferred_, txid);
        }
    }
    orphans_.erase(it);
}

void tx_orphanage::erase_for_peer(uint64_t peer) {
    std::vector<hash_digest> sent;
    for (auto const& [txid, item] : orphans_) {
        if (item.peer == peer) {
            sent.push_back(txid);
        }
    }
    for (auto const& txid : sent) {
        erase(txid);
    }
}

size_t tx_orphanage::erase_for_block(domain::chain::block const& block) {
    std::vector<hash_digest> resolved;
    for (auto const& tx : block.transactions()) {
        for (auto const& input : tx.inputs()) {
            auto const& spent = input.previous_output();
            auto const parent = by_parent_.find(spent.hash());
            if (parent == by_parent_.end()) {
                continue;
            }
            for (auto const& child : parent->second) {
                auto const& inputs = orphans_.at(child).tx->inputs();
                auto const spends = std::ranges::any_of(inputs, [&](auto const& own) {
                    return own.previous_output().hash() == spent.hash()
                        && own.previous_output().index() == spent.index();
                });
                if (spends) {
                    resolved.push_back(child);
                }
            }
        }
    }
    std::ranges::sort(resolved);
    resolved.erase(std::unique(resolved.begin(), resolved.end()), resolved.end());
    for (auto const& txid : resolved) {
        erase(txid);
    }
    return resolved.size();
}

void tx_orphanage::sweep(time_point now) {
    if (next_sweep_ > now) {
        return;
    }
    // As BCHN: the next sweep is sweep_interval after the earliest expiry
    // left, to batch the scan.
    auto earliest = now + expire_time - sweep_interval;
    std::vector<hash_digest> expired;
    for (auto const& [txid, item] : orphans_) {
        if (item.expires <= now) {
            expired.push_back(txid);
        } else {
            earliest = std::min(earliest, item.expires);
        }
    }
    for (auto const& txid : expired) {
        erase(txid);
    }
    next_sweep_ = earliest + sweep_interval;
}

// =============================================================================
// The channels
// =============================================================================

tx_relay_channels::tx_relay_channels()
    : commands(command_capacity)
    , tip_events(1)
{}

bool tx_relay_channels::submit(tx_relay_command command) {
    return commands.try_send(std::move(command));
}

void tx_relay_channels::tip_moved() {
    (void)tip_events.try_send(std::monostate{});
}

void tx_relay_channels::close() {
    commands.close();
    tip_events.close();
}

namespace {

// The ids and transactions a command carries, for the backlog's bounds.
size_t txids_in(tx_relay_command const& command) {
    if (auto const* announced = std::get_if<tx_announced>(&command)) {
        return announced->txids.size();
    }
    if (auto const* missing = std::get_if<tx_not_found>(&command)) {
        return missing->txids.size();
    }
    return 0;
}

size_t transactions_in(tx_relay_command const& command) {
    return std::holds_alternative<tx_received>(command) ? 1 : 0;
}

} // namespace

bool tx_relay_backlog::submit(tx_relay_channels& channels, tx_relay_command command) {
    flush(channels);
    if (pending_.empty() && channels.commands.try_send(tx_relay_command(command))) {
        return true;
    }
    return keep(std::move(command));
}

void tx_relay_backlog::flush(tx_relay_channels& channels) {
    while ( ! pending_.empty() && channels.commands.try_send(tx_relay_command(pending_.front()))) {
        txids_ -= txids_in(pending_.front());
        transactions_ -= transactions_in(pending_.front());
        pending_.pop_front();
    }
}

bool tx_relay_backlog::keep(tx_relay_command command) {
    auto const txids = txids_in(command);
    auto const transactions = transactions_in(command);
    if (txids_ + txids > max_txids || transactions_ + transactions > max_transactions) {
        return false;
    }
    txids_ += txids;
    transactions_ += transactions;
    pending_.push_back(std::move(command));
    return true;
}

namespace {

// Into the owner, waiting for room: what only the owner can undo — a peer
// marked busy, a transaction marked held — must reach it. False once closed.
::asio::awaitable<bool> report(tx_relay_channels& channels, tx_relay_command command) {
    auto const executor = co_await ::asio::this_coro::executor;
    auto completion = co_await ::asio::experimental::make_select(
        ::asio::experimental::send(channels.commands, std::move(command))
    ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
    auto& [ec, sent] = completion;
    (void)sent;
    co_return ! ec;
}

// Whether validation did not find inputs: an orphan.
bool missing_inputs(code const& result) {
    return result == error::missing_previous_output || result == error::orphan_transaction;
}

// Whether validation's answer means the transaction can never be valid on this
// tip. Missing inputs is not that: its parent may arrive next. Nor is an
// admission that raced a chain transition twice (stale_chain), or one that
// was cut short: neither judged the transaction.
bool rejected(code const& result) {
    return result
        && ! missing_inputs(result)
        && result != error::stale_chain
        && result != error::service_stopped
        && result != code(::asio::error::operation_aborted);
}

// The getdata for `txids`, in messages of at most max_getdata entries (BCHN
// MAX_GETDATA_SZ).
constexpr size_t max_getdata = 1000;

// One getdata to one peer, waiting for room in its queue as long as it takes,
// then the outcome to the owner. Everything by value: this outlives the call
// that started it.
::asio::awaitable<void> send_getdata(network::peer_session::ptr session,
                                     domain::message::get_data message, uint64_t peer,
                                     tx_relay_channels& channels) {
    auto const ec = co_await session->send(message);
    (void)co_await report(channels, tx_request_sent{peer, ec == error::success});
}

// How far back the scan steps along the branch it had seen to rejoin the
// connected chain after a reorganization. Past it, what the blocks in between
// would have resolved goes by expiry.
constexpr size_t max_scan_rewind = 100;

// The connected blocks after `from`, up to `to`, handed to the owner in order,
// then where the scan got to. A block whose parent is not the last one seen,
// or a tip at or below it, means the chain reorganized there: the scan steps
// back along what it had seen until it rejoins. A block that cannot be read
// ends the scan where it is; the next ring reads on from there.
::asio::awaitable<void> scan_connected(
    std::function<::asio::awaitable<domain::message::block::const_ptr>(size_t)> block_at,
    std::function<::asio::awaitable<std::optional<chain_point>>(hash_digest)> parent_of,
    chain_point from, chain_point to, tx_relay_channels& channels) {
    auto reached = from;
    size_t rewound = 0;
    auto const rewind = [&]() -> ::asio::awaitable<bool> {
        if (rewound == max_scan_rewind) {
            co_return false;
        }
        auto const parent = co_await parent_of(reached.hash);
        if ( ! parent) {
            co_return false;
        }
        reached = *parent;
        ++rewound;
        co_return true;
    };

    while (reached != to) {
        if (reached.height >= to.height) {
            if ( ! co_await rewind()) {
                reached = to;
            }
            continue;
        }
        auto const height = reached.height + 1;
        auto const block = co_await block_at(height);
        if ( ! block) {
            break;
        }
        if (block->header().previous_block_hash() != reached.hash) {
            if ( ! co_await rewind()) {
                reached = to;
            }
            continue;
        }
        chain_point const point{block->hash(), height};
        if ( ! co_await report(channels, tx_block_connected{block, point})) {
            co_return;
        }
        reached = point;
    }
    (void)co_await report(channels, tx_scan_ended{reached});
}

} // namespace

// =============================================================================
// The owner
// =============================================================================

namespace {

struct relay_peer {
    network::peer_session::ptr session;
    // A getdata to this peer is on its way. What follows it waits in the
    // tracker (take_unsent), not here.
    bool sending{false};
};

class relay_owner {
public:
    relay_owner(tx_relay_channels& channels, tx_relay_view view,
                tx_admission_channel& admission, tx_relay_spawner spawn)
        : channels_(channels)
        , view_(std::move(view))
        , admission_(admission)
        , spawn_(std::move(spawn))
    {
        if (view_.connected_tip) {
            seen_ = view_.connected_tip();
        }
    }

    std::optional<tx_request_tracker::time_point> next_wakeup() const {
        return tracker_.next_wakeup(slots());
    }

    // The connected tip moved: what it resolves is read from the blocks
    // connected since the last one seen, by a task of its own. With no orphans,
    // or before synchronization, there is nothing to resolve and the mark only
    // moves. One scan at a time: a ring during it scans again after it.
    void tip_moved() {
        if ( ! view_.connected_tip) {
            return;
        }
        if (scanning_) {
            rescan_ = true;
            return;
        }
        auto const tip = view_.connected_tip();
        if ( ! tip) {
            return;
        }
        if ( ! seen_ || orphans_.size() == 0 || ! view_.synchronized()) {
            seen_ = tip;
            return;
        }
        if (*seen_ == *tip) {
            return;
        }
        scanning_ = true;
        spawn_(scan_connected(view_.block_at, view_.parent_of, *seen_, *tip, channels_));
    }

    void handle(tx_relay_command command, tx_request_tracker::time_point now) {
        rejects_.reset_for(view_.tip());
        std::visit([&](auto& value) { on(value, now); }, command);
    }

    // Ask for whatever is due. A request for a peer the owner no longer
    // knows fails over at once, which can make more due now: hence the loop.
    void dispatch(tx_request_tracker::time_point now) {
        bool again = true;
        while (again) {
            again = false;
            for (auto const& request : tracker_.take_requests(now, slots()).asked) {
                auto const it = peers_.find(request.peer);
                if (it == peers_.end()) {
                    tracker_.disconnected(request.peer);
                    again = true;
                    continue;
                }
                send_next(request.peer, it->second);
            }
        }
    }

private:
    // Reserve only storage we own. Admission can take deliveries
    // directly, but its free slots can also go to released children.
    size_t slots() const {
        return tx_waiting_capacity - waiting_.size();
    }

    void on(tx_announced& value, tx_request_tracker::time_point now) {
        if ( ! view_.synchronized()) {
            return;
        }
        auto const peer = value.peer->nonce();
        remember(value.peer);
        auto const preferred = value.peer->is_preferred_download();
        for (auto const& txid : value.txids) {
            if (rejects_.contains(txid) || orphans_.contains(txid) || view_.in_mempool(txid)) {
                continue;
            }
            (void)tracker_.announced(peer, preferred, txid, now);
        }
    }

    void on(tx_not_found& value, tx_request_tracker::time_point) {
        for (auto const& txid : value.txids) {
            tracker_.not_found(value.peer, txid);
        }
    }

    void on(tx_received& value, tx_request_tracker::time_point now) {
        auto const txid = value.tx->hash();
        if ( ! view_.synchronized()) {
            tracker_.received(value.peer, txid);
            return;
        }
        // Unannounced or not, the sender is who its orphan's parents are
        // asked of (BCHN, TX_MISSING_INPUTS, AddTxAnnouncement from pfrom).
        if (value.session) {
            remember(value.session);
        }
        if (rejects_.contains(txid) || orphans_.contains(txid) || view_.in_mempool(txid)) {
            tracker_.forget(txid);
            return;
        }
        if (tracker_.held(txid)) {
            return;                                 // a copy is being validated
        }
        // A slot can open before we receive the corresponding verdict.
        if (orphans_.ready() == 0 && waiting_.empty() && admission_.try_send(tx_admission{value.tx, value.peer})) {
            tracker_.hold(txid);
            return;
        }
        // The delivery can wake us before the timer for the same instant.
        tracker_.expire_reservations(now);
        if (tracker_.reserved() < slots() || tracker_.reserved(txid)) {
            // Validation is behind: kept, in order, for when it has room.
            waiting_.push_back({value.tx, value.peer});
            tracker_.hold(txid);
            return;
        }
        // Behind by more than is kept: the transaction is not, but its
        // announcement is, until validation has room again.
        // An immediate retry would reserve each new slot ahead of the
        // incoming burst. Use the tracker's existing wakeup to let it drain.
        if ( ! tracker_.park(value.peer, txid, now + tx_request_tracker::retry_delay)) {
            spdlog::debug("[tx_relay] Transaction {} from peer {} dropped: validation is full "
                "and the peer is at its announcement bound", encode_hash(txid), value.peer);
        }
    }

    void on(tx_peer_gone& value, tx_request_tracker::time_point) {
        leave(value.peer);
    }

    void on(tx_request_sent& value, tx_request_tracker::time_point) {
        auto const it = peers_.find(value.peer);
        if (it == peers_.end()) {
            return;
        }
        it->second.sending = false;
        if ( ! value.sent) {
            // The session is stopping: what it was asked fails over now.
            leave(value.peer);
            return;
        }
        send_next(value.peer, it->second);
    }

    void on(tx_block_connected& value, tx_request_tracker::time_point) {
        auto const gone = orphans_.erase_for_block(*value.block);
        if (gone > 0) {
            spdlog::debug("[tx_relay] {} orphan(s) resolved by block {}", gone,
                encode_hash(value.point.hash));
        }
        seen_ = value.point;
    }

    void on(tx_scan_ended& value, tx_request_tracker::time_point) {
        seen_ = value.reached;
        scanning_ = false;
        if (rescan_) {
            rescan_ = false;
            tip_moved();
        }
    }

    void on(tx_admitted& value, tx_request_tracker::time_point now) {
        auto const txid = value.tx->hash();
        tracker_.forget(txid);
        if ( ! value.result) {
            orphans_.parent_admitted(txid);
        } else if (missing_inputs(value.result)) {
            orphan(value, now);
        } else if (rejected(value.result)) {
            rejects_.insert(txid);
        }
        feed();
    }

    // BCHN, TX_MISSING_INPUTS: rejected with a rejected parent; otherwise its
    // unknown parents are asked of the peer that sent it, and it is kept.
    void orphan(tx_admitted& value, tx_request_tracker::time_point now) {
        auto const txid = value.tx->hash();
        auto parents = std::move(value.missing_parents);
        std::ranges::sort(parents);
        parents.erase(std::unique(parents.begin(), parents.end()), parents.end());

        if (std::ranges::any_of(parents, [this](hash_digest const& parent) {
                return rejects_.contains(parent);
            })) {
            rejects_.insert(txid);
            return;
        }

        // A peer the owner does not know (it sent without announcing) cannot
        // be asked: the parents come from whoever announces them.
        auto const peer = peers_.find(value.peer);
        if (peer != peers_.end()) {
            auto const preferred = peer->second.session->is_preferred_download();
            for (auto const& parent : parents) {
                if (orphans_.contains(parent) || tracker_.held(parent) || view_.in_mempool(parent)) {
                    continue;
                }
                (void)tracker_.announced(value.peer, preferred, parent, now);
            }
        }

        if ( ! orphans_.add(value.tx, value.peer, now)) {
            spdlog::debug("[tx_relay] Orphan {} from peer {} not kept", encode_hash(txid), value.peer);
        }
    }

    // Give released children the next available slots even under sustained
    // input. Keep each retry until admission accepts it. The next verdict
    // drives another attempt if the channel is full.
    void feed() {
        while (auto next = orphans_.next_ready()) {
            auto const txid = next->tx->hash();
            if ( ! admission_.try_send(std::move(*next))) {
                return;
            }
            orphans_.erase(txid);
            tracker_.hold(txid);
        }
        while ( ! waiting_.empty() && admission_.try_send(tx_admission(waiting_.front()))) {
            waiting_.pop_front();
        }
    }

    // A peer is gone: what it was asked passes on, and its orphans go.
    void leave(uint64_t peer) {
        tracker_.disconnected(peer);
        orphans_.erase_for_peer(peer);
        peers_.erase(peer);
    }

    // A session whose end was not delivered (the channel was full) goes when
    // the next one arrives: the peers held stay bounded by those connected.
    void remember(network::peer_session::ptr const& session) {
        auto const peer = session->nonce();
        if ( ! peers_.contains(peer)) {
            forget_stopped_peers();
            peers_[peer].session = session;
            tracker_.connected(peer, session->is_outbound());
        }
    }

    void forget_stopped_peers() {
        std::vector<uint64_t> stopped;
        for (auto const& [nonce, state] : peers_) {
            if (state.session->stopped()) {
                stopped.push_back(nonce);
            }
        }
        for (auto const nonce : stopped) {
            leave(nonce);
        }
    }

    // One getdata at a time per peer, from a task of its own: the owner never
    // waits on a peer's queue.
    void send_next(uint64_t peer, relay_peer& state) {
        if (state.sending) {
            return;
        }
        auto batch = tracker_.take_unsent(peer, max_getdata);
        if (batch.empty()) {
            return;
        }

        auto request = domain::message::get_data::create(batch,
            domain::message::inventory_vector::type_id::transaction);
        if ( ! request) {
            spdlog::debug("[tx_relay] getdata for peer {} not built: {}", peer,
                request.error().message());
            for (auto const& txid : batch) {
                tracker_.not_found(peer, txid);
            }
            return;
        }

        state.sending = true;
        spawn_(send_getdata(state.session, std::move(*request), peer, channels_));
    }

    tx_relay_channels& channels_;
    tx_relay_view view_;
    tx_admission_channel& admission_;
    tx_relay_spawner spawn_;
    tx_request_tracker tracker_;
    recent_rejects rejects_;
    boost::unordered_flat_map<uint64_t, relay_peer> peers_;
    tx_orphanage orphans_;
    // Received, validation full: taken by it as it frees room. Bounded.
    std::deque<tx_admission> waiting_;
    // The last connected block whose orphans were resolved.
    std::optional<chain_point> seen_;
    bool scanning_{false};
    bool rescan_{false};
};

} // namespace

::asio::awaitable<void> tx_relay_task(
    tx_relay_channels& channels,
    tx_relay_view view,
    tx_admission_channel& admission,
    tx_relay_spawner spawn)
{
    spdlog::debug("[tx_relay] Task started");
    auto const executor = co_await ::asio::this_coro::executor;
    auto const view_now = [clock = view.now] {
        return clock ? clock() : tx_request_tracker::clock::now();
    };
    relay_owner owner(channels, std::move(view), admission, std::move(spawn));

    while (true) {
        auto const wake = owner.next_wakeup().value_or(tx_request_tracker::time_point::max());
        auto completion = co_await ::asio::experimental::make_select(
            ::asio::experimental::receive(channels.commands),
            ::asio::experimental::receive(channels.tip_events),
            ::asio::experimental::after(wake)
        ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto& [ec, selected] = completion;
        if (ec) {
            break;                                  // closed: the node is stopping
        }

        auto const now = view_now();
        if (selected.index == 0) {
            owner.handle(std::move(*selected.value<0>()), now);
        } else if (selected.index == 1) {
            owner.tip_moved();
        }
        owner.dispatch(now);
    }

    // The admission task ends after the transaction in hand.
    admission.close();
    spdlog::debug("[tx_relay] Task ended");
}

// =============================================================================
// The chain, as the owner reads it
// =============================================================================

tx_relay_view chain_relay_view(blockchain::block_chain& chain) {
    return {
        .synchronized = [&chain] { return chain.synchronization().synchronized(); },
        .in_mempool = [&chain](hash_digest const& txid) { return chain.mempool_ref().contains(txid); },
        .tip = [&chain] {
            auto const view = chain.chain_view();
            return view ? view->tip_hash : null_hash;
        },
        .connected_tip = [&chain]() -> std::optional<chain_point> {
            auto const view = chain.chain_view();
            if ( ! view) {
                return std::nullopt;
            }
            return chain_point{view->tip_hash, view->connected_tip_height};
        },
        .block_at = [&chain](size_t height) -> ::asio::awaitable<domain::message::block::const_ptr> {
            auto const read = co_await chain.fetch_block(height);
            co_return read ? read->first : nullptr;
        },
        .parent_of = [&chain](hash_digest hash) -> ::asio::awaitable<std::optional<chain_point>> {
            auto const read = co_await chain.fetch_block_header(hash);
            if ( ! read || read->second == 0) {
                co_return std::nullopt;
            }
            co_return chain_point{read->first->previous_block_hash(), read->second - 1};
        },
    };
}

// =============================================================================
// Admission
// =============================================================================

::asio::awaitable<void> tx_admission_task(
    tx_admission_channel& admission,
    tx_submit_fn submit,
    tx_relay_channels& channels)
{
    auto const executor = co_await ::asio::this_coro::executor;
    while (true) {
        auto completion = co_await ::asio::experimental::make_select(
            ::asio::experimental::receive(admission)
        ).async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        auto& [ec, selected] = completion;
        if (ec) {
            break;
        }
        auto const [tx, peer] = std::move(*selected.value<0>());
        auto const result = co_await submit(tx);
        if (result) {
            spdlog::debug("[tx_relay] Transaction {} not admitted: {}",
                encode_hash(tx->hash()), result.message());
        }
        // What validation did not find is read off the inputs it populated.
        auto missing = missing_inputs(result) ? tx->missing_previous_transactions() : hash_list{};
        if ( ! co_await report(channels, tx_admitted{tx, peer, result, std::move(missing)})) {
            break;
        }
    }
    spdlog::debug("[tx_relay] Admission task ended");
}

} // namespace kth::node::detail
