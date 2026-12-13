// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_CAPNP_RPC_BRIDGE_HPP
#define KTH_NODE_CAPNP_RPC_BRIDGE_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/any_io_executor.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <kj/async.h>

#include <kth/infrastructure/hash_define.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/capnp_rpc/reader.hpp>
#include <kth/node/capnp_rpc/server.hpp>

// The seam between the two runtimes. Everything that crosses it is a value
// (moved, never shared) or one of these thread-safe primitives:
//
//   KJ thread -> owner strand : a bounded asio concurrent_channel `mailbox`.
//                               try_send only; the KJ loop never waits. The KJ
//                               thread's exit is posted to the strand instead,
//                               which cannot fail, so it is never lost.
//   owner strand -> KJ thread : a kj CrossThreadPromiseFulfiller per call.
//                               fulfill() is const and thread-safe, and a no-op
//                               once the call (or the whole KJ loop) is gone.
//   anyone -> KJ thread       : a std::stop_source. The KJ thread's
//                               stop_callback fulfills the loop's stop promise.
//   both                      : `in_flight`, the one shared count. A slot is
//                               taken on the KJ thread, where admission is
//                               decided before any message is sent, and given
//                               back on the strand, when the operation it covers
//                               has ended there; a message round trip either way
//                               would let admission run ahead of the work it
//                               bounds.
//
// KJ objects (promises, capabilities, streams) are created, used and destroyed
// on the KJ thread only. Chain objects are touched on the owner strand only.

namespace kth::node::capnp_rpc::detail {

enum class op_kind {
    chain_info, block, transaction, submit_transaction,
    block_template, block_template_light, submit_block, submit_block_light,
    create_new_block, template_transactions, wait_next_template, submit_solution,
};

struct bridge;

// Owner of one held template entry in the reader. Move-only so ownership crosses
// from the owner strand to the KJ thread inside a reply and returns cleanly via
// `schedule_template_release` regardless of whether the capability is kept,
// dropped early, or abandoned during shutdown.
struct owner_template_guard {
    owner_template_guard() = default;
    owner_template_guard(uint64_t id, bridge* shared) noexcept
        : id_(id), shared_(shared) {}
    owner_template_guard(owner_template_guard const&) = delete;
    owner_template_guard& operator=(owner_template_guard const&) = delete;
    owner_template_guard(owner_template_guard&& other) noexcept
        : id_(std::exchange(other.id_, 0))
        , shared_(std::exchange(other.shared_, nullptr)) {}
    owner_template_guard& operator=(owner_template_guard&& other) noexcept {
        if (this != &other) {
            reset();
            id_ = std::exchange(other.id_, 0);
            shared_ = std::exchange(other.shared_, nullptr);
        }
        return *this;
    }
    ~owner_template_guard() { reset(); }

    uint64_t id() const noexcept { return id_; }
    void release() noexcept {
        id_ = 0;
        shared_ = nullptr;
    }

private:
    void reset();

    uint64_t id_{0};
    bridge* shared_{nullptr};
};

struct owned_template {
    created_template tmpl;
    owner_template_guard guard;
};

struct owned_wait_next {
    std::optional<owned_template> next;
};

// What the owner strand answers a call with. Plain data (plus move-only
// owner_template_guard for capabilities handed to the KJ thread).
using reply = std::variant<failure, chain_info, block_data, transaction_data, submitted_transaction,
    full_template, light_template, submitted_block, owned_template, template_transactions,
    owned_wait_next>;
using completion = kj::Own<const kj::CrossThreadPromiseFulfiller<reply>>;
using stop_signal = kj::Own<const kj::CrossThreadPromiseFulfiller<void>>;

struct request_msg {
    uint64_t id{0};
    op_kind kind{op_kind::chain_info};
    hash_digest hash{};
    // submit_transaction, submit_block, submit_block_light, submit_solution:
    // bytes copied out of the client's message once the call is admitted.
    data_chunk payload;
    // submit_block_light: the job the block was built on.
    std::string job_id;
    // template_transactions, wait_next_template, submit_solution.
    uint64_t template_id{0};
    wait_next_options wait_options{};
    uint32_t version{0};
    uint32_t timestamp{0};
    uint32_t nonce{0};
    completion done;
};

struct cancel_msg {
    uint64_t id;
};

// The KJ loop is up and listening.
struct listening_msg {
    uint16_t port;
};

// Wakes the owner so it re-evaluates its state; carries nothing.
struct wake_msg {};

struct stop_msg {};

using command = std::variant<request_msg, cancel_msg, listening_msg, wake_msg, stop_msg>;
using mailbox_type = ::asio::experimental::concurrent_channel<void(std::error_code, command)>;

struct credentials {
    std::string expected;   // "user:password"
};

// State shared by both sides. Owned by the server; outlives the KJ thread.
struct bridge {
    bridge(::asio::any_io_executor owner, limits const& lim)
        : lim(lim)
        // Per admitted regular or waiter call at most: one request, one cancel;
        // plus room for held template turnover and one-offs. A full mailbox
        // refuses the next call (busy) rather than queue it.
        , mailbox(owner, 2 * (lim.max_in_flight + lim.max_waiters) + lim.max_templates + 16) {}

    limits const lim;
    mailbox_type mailbox;
    // Admitted calls whose owner-side work has not finished: see the seam above.
    std::atomic<size_t> in_flight{0};
    std::atomic<size_t> waiters_in_flight{0};
    std::atomic<size_t> templates_held{0};
    // Template releases posted back to the owner strand not yet executed there.
    std::atomic<size_t> pending_releases{0};
    std::function<void(uint64_t)> release_template;
    // Asks the KJ loop (and the owner) to stop. Thread-safe, never blocks,
    // idempotent, and works before the loop exists.
    std::stop_source stop;
    // KJ thread only.
    uint64_t next_id{1};
    // KJ thread only: server_options::on_connection_released.
    std::function<void()> on_connection_released;

    [[nodiscard]] static bool try_admit_slot(std::atomic<size_t>& counter, size_t max) {
        auto current = counter.load(std::memory_order_relaxed);
        while (current < max) {
            if (counter.compare_exchange_weak(current, current + 1,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool try_admit() {
        return try_admit_slot(in_flight, lim.max_in_flight);
    }

    void release() {
        in_flight.fetch_sub(1, std::memory_order_acq_rel);
    }

    [[nodiscard]] bool try_admit_waiter() {
        return try_admit_slot(waiters_in_flight, lim.max_waiters);
    }

    void release_waiter() {
        waiters_in_flight.fetch_sub(1, std::memory_order_acq_rel);
    }

    [[nodiscard]] bool try_admit_template() {
        return try_admit_slot(templates_held, lim.max_templates);
    }

    void release_template_slot() {
        templates_held.fetch_sub(1, std::memory_order_acq_rel);
    }

    void schedule_template_release(uint64_t id) {
        if (id != 0 && release_template) {
            pending_releases.fetch_add(1, std::memory_order_acq_rel);
            release_template(id);
        }
    }

    // Never blocks. A full mailbox is not an error here: see callers.
    bool post(command&& msg) {
        return mailbox.try_send(std::error_code{}, std::move(msg));
    }
};

inline void owner_template_guard::reset() {
    auto* target = std::exchange(shared_, nullptr);
    auto const released_id = std::exchange(id_, 0);
    if (target != nullptr && released_id != 0) {
        target->schedule_template_release(released_id);
    }
}

// How the KJ thread tells the owner it is finished with every KJ object: run on
// the owner strand, with the error that ended it (empty on a clean exit).
using exited_fn = std::function<void(std::string)>;

// The body of the KJ transport thread. Returns when stop is requested, the
// listener fails, or binding fails; all KJ objects are destroyed before it
// calls `exited`, last.
void run_kj_thread(bridge& shared, credentials creds, std::string bind, uint16_t port,
    exited_fn exited);

} // namespace kth::node::capnp_rpc::detail

#endif // KTH_NODE_CAPNP_RPC_BRIDGE_HPP
