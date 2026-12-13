// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The KJ side of the Cap'n Proto RPC backend. Everything in this file runs on
// the one KJ transport thread, and it never touches chain state: a call becomes
// a request_msg, and the answer comes back through a cross-thread fulfiller.
// See bridge.hpp for the seam and docs/capnproto-rpc.md for the rationale.

#include "capnp_rpc/bridge.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <capnp/rpc-twoparty.h>
#include <capnp/rpc.h>
#include <kj/async-io.h>
#include <kj/debug.h>
#include <kj/exception.h>
#include <spdlog/spdlog.h>

#include <kth/rpc/v1/chain.capnp.h>

namespace kth::node::capnp_rpc::detail {

namespace {

namespace v1 = ::kth::rpc::v1;

constexpr size_t hash_size = 32;
// Ends a connection that just failed its last login after the error reply has
// had time to be written.
constexpr auto close_grace = std::chrono::milliseconds(200);

// Compare without an early exit on the first differing byte.
bool equal_constant_time(std::string const& a, std::string const& b) {
    auto const size = std::max(a.size(), b.size());
    uint8_t diff = a.size() == b.size() ? 0 : 1;
    for (size_t i = 0; i < size; ++i) {
        uint8_t const x = i < a.size() ? uint8_t(a[i]) : 0;
        uint8_t const y = i < b.size() ? uint8_t(b[i]) : 0;
        diff |= uint8_t(x ^ y);
    }
    return diff == 0;
}

v1::ErrorCode to_wire(status code) {
    switch (code) {
        case status::invalid_argument:   return v1::ErrorCode::INVALID_ARGUMENT;
        case status::not_found:          return v1::ErrorCode::NOT_FOUND;
        case status::resource_exhausted: return v1::ErrorCode::RESOURCE_EXHAUSTED;
        case status::unavailable:        return v1::ErrorCode::UNAVAILABLE;
        case status::internal:           return v1::ErrorCode::INTERNAL;
        case status::missing_inputs:     return v1::ErrorCode::MISSING_INPUTS;
        case status::already_in_chain:   return v1::ErrorCode::ALREADY_IN_CHAIN;
        case status::mempool_conflict:   return v1::ErrorCode::MEMPOOL_CONFLICT;
        case status::rejected:           return v1::ErrorCode::REJECTED;
    }
    return v1::ErrorCode::INTERNAL;
}

void set_error(v1::Error::Builder out, failure const& error) {
    out.setCode(to_wire(error.code));
    out.setMessage(error.message.c_str());
}

void set_hash(capnp::Data::Builder out, hash_digest const& hash) {
    std::memcpy(out.begin(), hash.data(), hash_size);
}

failure unexpected_reply() {
    return {status::internal, "internal error"};
}

void fill(v1::ChainInfoResult::Builder out, reply const& answer) {
    if (auto const* info = std::get_if<chain_info>(&answer)) {
        auto ok = out.initOk();
        ok.setBlockHeight(info->block_height);
        ok.setHeaderHeight(info->header_height);
        set_hash(ok.initBestBlockHash(hash_size), info->best_block_hash);
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::BlockResult::Builder out, hash_digest const& hash, reply const& answer) {
    if (auto const* block = std::get_if<block_data>(&answer)) {
        auto ok = out.initOk();
        set_hash(ok.initHash(hash_size), hash);
        ok.setHeight(block->height);
        auto wire = ok.initWire(block->wire.size());
        if ( ! block->wire.empty()) {
            std::memcpy(wire.begin(), block->wire.data(), block->wire.size());
        }
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::TransactionResult::Builder out, hash_digest const& hash, reply const& answer) {
    if (auto const* tx = std::get_if<transaction_data>(&answer)) {
        auto ok = out.initOk();
        set_hash(ok.initHash(hash_size), hash);
        auto wire = ok.initWire(tx->wire.size());
        if ( ! tx->wire.empty()) {
            std::memcpy(wire.begin(), tx->wire.data(), tx->wire.size());
        }
        if (tx->confirmed) {
            auto position = ok.getLocation().initConfirmed();
            position.setBlockHeight(tx->confirmed->block_height);
            position.setIndex(tx->confirmed->index);
        } else {
            ok.getLocation().setMempool();
        }
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::SubmitTransactionResult::Builder out, reply const& answer) {
    if (auto const* submitted = std::get_if<submitted_transaction>(&answer)) {
        set_hash(out.initOk().initHash(hash_size), submitted->hash);
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

v1::BlockVerdict to_wire(block_verdict verdict) {
    switch (verdict) {
        case block_verdict::accepted:               return v1::BlockVerdict::ACCEPTED;
        case block_verdict::duplicate:              return v1::BlockVerdict::DUPLICATE;
        case block_verdict::duplicate_invalid:      return v1::BlockVerdict::DUPLICATE_INVALID;
        case block_verdict::duplicate_inconclusive: return v1::BlockVerdict::DUPLICATE_INCONCLUSIVE;
        case block_verdict::inconclusive:           return v1::BlockVerdict::INCONCLUSIVE;
        case block_verdict::rejected:               return v1::BlockVerdict::REJECTED;
    }
    return v1::BlockVerdict::REJECTED;
}

void set_data(capnp::Data::Builder out, data_chunk const& bytes) {
    if ( ! bytes.empty()) {
        std::memcpy(out.begin(), bytes.data(), bytes.size());
    }
}

void set_next_block(v1::BlockTemplate::Builder out, next_block const& block) {
    out.setVersion(block.version);
    set_hash(out.initPreviousBlockHash(hash_size), block.previous_block_hash);
    out.setHeight(block.height);
    out.setBits(block.bits);
    set_hash(out.initTarget(hash_size), block.target);
    out.setMinTime(block.min_time);
    out.setCurrentTime(block.current_time);
    out.setCoinbaseValue(block.coinbase_value);
    out.setSizeLimit(block.size_limit);
    out.setSigchecksLimit(block.sigchecks_limit);
    if (block.progress) {
        auto progress = out.getProgress().initKnown();
        progress.setTicks(block.progress->ticks);
        progress.setTargetTime(block.progress->target_time);
    } else {
        out.getProgress().setNone();
    }
}

void fill_template_txs(capnp::List<v1::TemplateTransaction>::Builder out,
    std::vector<template_transaction> const& txs) {
    for (size_t i = 0; i < txs.size(); ++i) {
        auto const& tx = txs[i];
        auto entry = out[unsigned(i)];
        set_data(entry.initWire(tx.wire.size()), tx.wire);
        set_hash(entry.initHash(hash_size), tx.hash);
        auto depends = entry.initDepends(unsigned(tx.depends.size()));
        for (size_t j = 0; j < tx.depends.size(); ++j) {
            depends.set(unsigned(j), tx.depends[j]);
        }
        entry.setFee(tx.fee);
        entry.setSigchecks(tx.sigchecks);
    }
}

void fill(v1::FullTemplateResult::Builder out, reply const& answer) {
    if (auto const* full = std::get_if<full_template>(&answer)) {
        auto ok = out.initOk();
        set_next_block(ok.initNextBlock(), full->block);
        fill_template_txs(ok.initTransactions(unsigned(full->transactions.size())), full->transactions);
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::TemplateTransactionsResult::Builder out, reply const& answer) {
    if (auto const* txs = std::get_if<template_transactions>(&answer)) {
        fill_template_txs(out.initOk(unsigned(txs->transactions.size())), txs->transactions);
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::LightTemplateResult::Builder out, reply const& answer) {
    if (auto const* light = std::get_if<light_template>(&answer)) {
        auto ok = out.initOk();
        set_next_block(ok.initNextBlock(), light->block);
        ok.setJobId(light->job_id.c_str());
        auto branch = ok.initMerkleBranch(unsigned(light->merkle_branch.size()));
        for (size_t i = 0; i < light->merkle_branch.size(); ++i) {
            set_hash(branch.init(unsigned(i), hash_size), light->merkle_branch[i]);
        }
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::SubmitBlockResult::Builder out, reply const& answer) {
    if (auto const* block = std::get_if<submitted_block>(&answer)) {
        auto ok = out.initOk();
        set_hash(ok.initHash(hash_size), block->hash);
        ok.setVerdict(to_wire(block->verdict));
        ok.setReason(block->reason.c_str());
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

struct connection;

// What the transport knows of all its connections. KJ thread only.
struct transport_state {
    size_t authenticated = 0;
    size_t unauthenticated = 0;
    std::vector<connection*> live;

    // Answers written to the connections and not yet taken by their clients.
    size_t queued_bytes() const;
};

// Per-connection state, shared by the connection's servers and call guards.
struct conn_state : kj::Refcounted {
    conn_state(bridge& shared, transport_state& transport, credentials const& creds, kj::Timer& timer)
        : shared(shared), transport(transport), creds(creds), timer(timer) {}

    ~conn_state() {
        if (shared.on_connection_released) shared.on_connection_released();
    }

    bridge& shared;
    transport_state& transport;
    credentials const& creds;
    kj::Timer& timer;
    size_t in_flight = 0;
    size_t waiters_in_flight = 0;
    size_t templates_held = 0;
    size_t login_failures = 0;
    bool authenticated = false;
    bool closing = false;
    kj::Own<kj::PromiseFulfiller<void>> close;
    kj::Promise<void> deadline = nullptr;

    void schedule_close(std::chrono::milliseconds after) {
        if (closing) return;
        closing = true;
        deadline = timer.afterDelay(after.count() * kj::MILLISECONDS).then([this]() {
            if (close) close->fulfill();
        }).eagerlyEvaluate(nullptr);
    }
};

// Lives exactly as long as one admitted call's server-side promise. Destroying
// it before the answer arrived is the cancellation signal: the client dropped
// the call, the connection closed, or the transport is shutting down.
struct call_guard {
    call_guard(bridge& shared, kj::Own<conn_state> conn, uint64_t id, bool waiter)
        : shared(shared), conn(kj::mv(conn)), id(id), is_waiter(waiter) {}
    ~call_guard() {
        --(is_waiter ? conn->waiters_in_flight : conn->in_flight);
        if ( ! answered) {
            // A full mailbox only loses the early cancel; the owner still ends
            // the operation, and cancels everything left on shutdown.
            (void)shared.post(cancel_msg{id});
        }
    }
    bridge& shared;
    kj::Own<conn_state> conn;
    uint64_t id;
    bool is_waiter = false;
    bool answered = false;
};

struct template_reservation {
    explicit template_reservation(kj::Own<conn_state> conn)
        : conn(kj::mv(conn)) {}
    ~template_reservation() {
        if (held) {
            --conn->templates_held;
            conn->shared.release_template_slot();
        }
    }
    bool try_acquire() {
        auto const& lim = conn->shared.lim;
        if (conn->templates_held >= lim.max_templates_per_connection ||
            ! conn->shared.try_admit_template()) {
            return false;
        }
        ++conn->templates_held;
        held = true;
        return true;
    }
    void release_ownership() noexcept { held = false; }

    kj::Own<conn_state> conn;
    bool held = false;
};

// Admit, hand to the owner strand, and wait for the answer without blocking
// the KJ loop. `deliver` runs on this thread and writes the results.
// `payload` belongs to the call's parameters and is copied into the request
// only once the call is admitted, so a refused call costs no copy.
template <typename Deliver>
kj::Promise<void> submit_call(conn_state& conn, request_msg request, bool is_waiter,
    Deliver deliver, capnp::Data::Reader payload = {}) {
    auto const& lim = conn.shared.lim;
    auto reject = [&](failure const& why) {
        deliver(reply{why});
        return kj::READY_NOW;
    };

    // Answers count against the transport until their clients read them: a
    // client that asks and never reads would otherwise grow them without
    // bound. Past the bound, nothing more is answered until they drain.
    if (conn.transport.queued_bytes() >= lim.max_queued_bytes) {
        return reject({status::resource_exhausted,
            "answers are waiting for their clients to read them; retry later"});
    }
    auto& conn_count = is_waiter ? conn.waiters_in_flight : conn.in_flight;
    auto const conn_limit = is_waiter ? lim.max_waiters_per_connection : lim.max_in_flight_per_connection;
    bool admitted = false;
    if (conn_count < conn_limit) {
        admitted = is_waiter ? conn.shared.try_admit_waiter() : conn.shared.try_admit();
    }
    if ( ! admitted) {
        return reject({status::resource_exhausted,
            is_waiter ? "too many template waiters in flight; retry later"
                      : "too many calls in flight; retry later"});
    }

    auto paf = kj::newPromiseAndCrossThreadFulfiller<reply>();
    auto const id = conn.shared.next_id++;
    ++conn_count;
    auto guard = kj::heap<call_guard>(conn.shared, kj::addRef(conn), id, is_waiter);
    request.id = id;
    request.done = kj::mv(paf.fulfiller);
    request.payload = data_chunk(payload.begin(), payload.end());

    if ( ! conn.shared.post(std::move(request))) {
        // The mailbox holds a request and a cancel per admitted call, but a
        // cancel for a call answered a moment ago can still be in it: then
        // this call is refused rather than queued.
        if (is_waiter) conn.shared.release_waiter();
        else conn.shared.release();
        guard->answered = true;
        return reject({status::unavailable, "node is busy; retry later"});
    }

    auto* raw = guard.get();
    return kj::mv(paf.promise).then([raw, deliver = kj::mv(deliver)](reply&& answer) mutable {
        raw->answered = true;
        deliver(std::move(answer));
    }).attach(kj::mv(guard));
}

template <typename SetError, typename Deliver>
kj::Promise<void> submit_with_template(conn_state& conn, request_msg request, bool is_waiter,
    SetError set_err, Deliver deliver) {
    auto reserved = kj::heap<template_reservation>(kj::addRef(conn));
    if ( ! reserved->try_acquire()) {
        set_err(failure{status::resource_exhausted, "too many templates held; retry later"});
        return kj::READY_NOW;
    }
    auto* raw_res = reserved.get();
    return submit_call(conn, std::move(request), is_waiter,
        [deliver = kj::mv(deliver), raw_res](reply&& answer) mutable {
            deliver(std::move(answer), *raw_res);
        }).attach(kj::mv(reserved));
}

class mining_template_server final : public v1::MiningTemplate::Server {
public:
    mining_template_server(kj::Own<conn_state> conn, uint64_t template_id,
        owner_template_guard guard)
        : conn_(kj::mv(conn))
        , template_id_(template_id)
        , owner_guard_(std::move(guard)) {}

    ~mining_template_server() noexcept {
        --conn_->templates_held;
        conn_->shared.release_template_slot();
    }

protected:
    kj::Promise<void> getTransactions(GetTransactionsContext context) override {
        request_msg req;
        req.kind = op_kind::template_transactions;
        req.template_id = template_id_;
        return submit_call(*conn_, std::move(req), /*is_waiter*/ false,
            [context](reply&& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> waitNext(WaitNextContext context) override;

    kj::Promise<void> submitSolution(SubmitSolutionContext context) override {
        auto const params = context.getParams();
        auto const coinbase = params.getCoinbase();
        request_msg req;
        req.kind = op_kind::submit_solution;
        req.template_id = template_id_;
        req.version = params.getVersion();
        req.timestamp = params.getTimestamp();
        req.nonce = params.getNonce();
        return submit_call(*conn_, std::move(req), /*is_waiter*/ false,
            [context](reply&& answer) mutable {
                fill(context.getResults().initResult(), answer);
            }, coinbase);
    }

private:
    kj::Own<conn_state> conn_;
    uint64_t template_id_;
    owner_template_guard owner_guard_;
};

void fill_new_block(v1::NewBlock::Builder out, owned_template&& created,
    kj::Own<conn_state> conn, template_reservation& reserved) {
    set_next_block(out.initNextBlock(), created.tmpl.block);
    auto branch = out.initMerkleBranch(unsigned(created.tmpl.merkle_branch.size()));
    for (size_t i = 0; i < created.tmpl.merkle_branch.size(); ++i) {
        set_hash(branch.init(unsigned(i), hash_size), created.tmpl.merkle_branch[i]);
    }
    reserved.release_ownership();
    out.setTemplate(kj::heap<mining_template_server>(
        kj::mv(conn), created.tmpl.id, std::move(created.guard)));
}

void fill(v1::MiningTemplateResult::Builder out, reply&& answer,
    kj::Own<conn_state> conn, template_reservation& reserved) {
    if (auto* created = std::get_if<owned_template>(&answer)) {
        fill_new_block(out.initOk(), std::move(*created), kj::mv(conn), reserved);
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

void fill(v1::WaitNextResult::Builder out, reply&& answer,
    kj::Own<conn_state> conn, template_reservation& reserved) {
    if (auto* waited = std::get_if<owned_wait_next>(&answer)) {
        if (waited->next) {
            fill_new_block(out.initNext(), std::move(*waited->next), kj::mv(conn), reserved);
        } else {
            out.setTimedOut();
        }
    } else if (auto const* error = std::get_if<failure>(&answer)) {
        set_error(out.initError(), *error);
    } else {
        set_error(out.initError(), unexpected_reply());
    }
}

kj::Promise<void> mining_template_server::waitNext(WaitNextContext context) {
    auto const opts = context.getParams().getOptions();
    request_msg req;
    req.kind = op_kind::wait_next_template;
    req.template_id = template_id_;
    req.wait_options = wait_next_options{
        opts.getTimeoutMs(), opts.getMinMempoolWaitMs(), opts.getFeeThreshold()};
    return submit_with_template(*conn_, std::move(req), /*is_waiter*/ true,
        [context](failure const& why) mutable {
            set_error(context.getResults().initResult().initError(), why);
        },
        [context, conn = kj::addRef(*conn_)](reply&& answer, template_reservation& reserved) mutable {
            fill(context.getResults().initResult(), std::move(answer), kj::mv(conn), reserved);
        });
}

class chain_server final : public v1::Chain::Server {
public:
    explicit chain_server(kj::Own<conn_state> conn)
        : conn_(kj::mv(conn)) {}

protected:
    kj::Promise<void> getChainInfo(GetChainInfoContext context) override {
        return submit(op_kind::chain_info, hash_digest{},
            [context](reply const& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> getBlock(GetBlockContext context) override {
        hash_digest hash;
        if ( ! read_hash(context.getParams().getHash(), hash)) {
            set_error(context.getResults().initResult().initError(), bad_hash(context.getParams().getHash()));
            return kj::READY_NOW;
        }
        return submit(op_kind::block, hash,
            [context, hash](reply const& answer) mutable {
                fill(context.getResults().initResult(), hash, answer);
            });
    }

    kj::Promise<void> getTransaction(GetTransactionContext context) override {
        hash_digest hash;
        if ( ! read_hash(context.getParams().getHash(), hash)) {
            set_error(context.getResults().initResult().initError(), bad_hash(context.getParams().getHash()));
            return kj::READY_NOW;
        }
        return submit(op_kind::transaction, hash,
            [context, hash](reply const& answer) mutable {
                fill(context.getResults().initResult(), hash, answer);
            });
    }

    kj::Promise<void> submitTransaction(SubmitTransactionContext context) override {
        // The bytes are not looked at here: the owner strand decodes them, and
        // answers invalidArgument for what is not a transaction.
        return submit(op_kind::submit_transaction, hash_digest{}, context.getParams().getWire(),
            [context](reply const& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> getBlockTemplate(GetBlockTemplateContext context) override {
        return submit(op_kind::block_template, hash_digest{},
            [context](reply const& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> getBlockTemplateLight(GetBlockTemplateLightContext context) override {
        return submit(op_kind::block_template_light, hash_digest{},
            [context](reply const& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> submitBlock(SubmitBlockContext context) override {
        // Decoded on the owner strand, as a transaction is.
        return submit(op_kind::submit_block, hash_digest{}, context.getParams().getWire(),
            [context](reply const& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> submitBlockLight(SubmitBlockLightContext context) override {
        auto const params = context.getParams();
        auto const job_id = params.getJobId();
        return submit(op_kind::submit_block_light, hash_digest{}, params.getWire(),
            std::string(job_id.begin(), job_id.end()),
            [context](reply const& answer) mutable {
                fill(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> createNewBlock(CreateNewBlockContext context) override {
        request_msg req;
        req.kind = op_kind::create_new_block;
        return submit_with_template(*conn_, std::move(req), /*is_waiter*/ false,
            [context](failure const& why) mutable {
                set_error(context.getResults().initResult().initError(), why);
            },
            [context, conn = kj::addRef(*conn_)](reply&& answer, template_reservation& reserved) mutable {
                fill(context.getResults().initResult(), std::move(answer), kj::mv(conn), reserved);
            });
    }

private:
    static bool read_hash(capnp::Data::Reader in, hash_digest& out) {
        if (in.size() != hash_size) return false;
        std::memcpy(out.data(), in.begin(), hash_size);
        return true;
    }

    static failure bad_hash(capnp::Data::Reader in) {
        return {status::invalid_argument,
            fmt::format("hash must be exactly 32 bytes, got {}", in.size())};
    }

    template <typename Deliver>
    kj::Promise<void> submit(op_kind kind, hash_digest const& hash, Deliver deliver) {
        return submit(kind, hash, capnp::Data::Reader(), kj::mv(deliver));
    }

    template <typename Deliver>
    kj::Promise<void> submit(op_kind kind, hash_digest const& hash, capnp::Data::Reader payload,
        Deliver deliver) {
        return submit(kind, hash, payload, std::string(), kj::mv(deliver));
    }

    template <typename Deliver>
    kj::Promise<void> submit(op_kind kind, hash_digest const& hash, capnp::Data::Reader payload,
        std::string job_id, Deliver deliver) {
        request_msg req;
        req.kind = kind;
        req.hash = hash;
        req.job_id = std::move(job_id);
        return submit_call(*conn_, std::move(req), /*is_waiter*/ false, kj::mv(deliver), payload);
    }

    kj::Own<conn_state> conn_;
};

class gateway_server final : public v1::Gateway::Server {
public:
    explicit gateway_server(kj::Own<conn_state> conn)
        : conn_(kj::mv(conn)) {}

protected:
    kj::Promise<void> login(LoginContext context) override {
        auto out = context.getResults().initResult();
        if (conn_->closing) {
            set_error(out.initError(), {status::unavailable, "connection is closing"});
            return kj::READY_NOW;
        }

        auto params = context.getParams();
        std::string supplied = std::string(params.getUser().cStr(), params.getUser().size());
        supplied += ':';
        supplied.append(params.getPassword().cStr(), params.getPassword().size());

        if (equal_constant_time(supplied, conn_->creds.expected)) {
            KJ_IF_MAYBE(chain, chain_) {
                // Logged in already: the same capability, not one more.
                out.setChain(*chain);
                return kj::READY_NOW;
            }
            auto& transport = conn_->transport;
            if (transport.authenticated >= conn_->shared.lim.max_connections) {
                set_error(out.initError(), {status::resource_exhausted,
                    "too many clients are connected; retry later"});
                conn_->schedule_close(close_grace);
                return kj::READY_NOW;
            }
            conn_->authenticated = true;
            --transport.unauthenticated;
            ++transport.authenticated;
            v1::Chain::Client chain = kj::heap<chain_server>(kj::addRef(*conn_));
            chain_ = chain;
            out.setChain(kj::mv(chain));
            return kj::READY_NOW;
        }

        auto error = out.initError();
        error.setCode(v1::ErrorCode::UNAUTHENTICATED);
        error.setMessage("invalid credentials");
        if (++conn_->login_failures >= conn_->shared.lim.max_login_failures) {
            conn_->schedule_close(close_grace);
        }
        return kj::READY_NOW;
    }

private:
    kj::Own<conn_state> conn_;
    // The one Chain capability a login hands out, for every later login too.
    // Here, not in conn_state: the chain server holds conn_state, and a
    // capability kept there would keep both alive after the connection.
    kj::Maybe<v1::Chain::Client> chain_;
};

struct connection {
    connection(kj::Own<kj::AsyncIoStream> accepted, bridge& shared, transport_state& transport,
        credentials const& creds, kj::Timer& timer)
        : state(kj::refcounted<conn_state>(shared, transport, creds, timer))
        , stream(kj::mv(accepted))
        , network(*stream, capnp::rpc::twoparty::Side::SERVER,
              capnp::ReaderOptions{std::max<size_t>(shared.lim.max_request_bytes / 8, 64), 16})
        , rpc(capnp::makeRpcServer(network, v1::Gateway::Client(kj::heap<gateway_server>(kj::addRef(*state))))) {
        rpc.setFlowLimit(std::max<size_t>(shared.lim.max_request_bytes / 8, 64) *
            shared.lim.max_in_flight_per_connection);
    }

    kj::Own<conn_state> state;
    kj::Own<kj::AsyncIoStream> stream;
    capnp::TwoPartyVatNetwork network;
    capnp::RpcSystem<capnp::rpc::twoparty::VatId> rpc;
};

size_t transport_state::queued_bytes() const {
    size_t total = 0;
    for (auto* open : live) {
        total += open->network.getCurrentQueueSize();
    }
    return total;
}

class service final : private kj::TaskSet::ErrorHandler {
public:
    service(bridge& shared, credentials const& creds, kj::Timer& timer)
        : shared_(shared), creds_(creds), timer_(timer), tasks_(*this) {}

    kj::Promise<void> accept_loop(kj::ConnectionReceiver& receiver) {
        return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> stream) {
            adopt(kj::mv(stream));
            return accept_loop(receiver);
        }, [this, &receiver](kj::Exception&& error) {
            // Typically a resource shortage (descriptors). Not fatal: back off
            // briefly and keep listening; the owner's stop ends this loop.
            spdlog::warn("[capnp-rpc] accept failed: {}; retrying", error.getDescription().cStr());
            return timer_.afterDelay(100 * kj::MILLISECONDS).then([this, &receiver]() {
                return accept_loop(receiver);
            });
        });
    }

private:
    void adopt(kj::Own<kj::AsyncIoStream> stream) {
        // Connections not logged in yet have a quota of their own, so they can
        // never keep logged-in clients out; logged-in ones are bounded at login.
        if (transport_.unauthenticated >= shared_.lim.max_unauthenticated) {
            return;   // dropped: closing the stream refuses the connection
        }
        ++transport_.unauthenticated;
        auto conn = kj::heap<connection>(kj::mv(stream), shared_, transport_, creds_, timer_);
        transport_.live.push_back(conn.get());
        auto closed = kj::newPromiseAndFulfiller<void>();
        conn->state->close = kj::mv(closed.fulfiller);
        conn->state->deadline = timer_.afterDelay(
                int64_t(shared_.lim.login_timeout.count()) * kj::MILLISECONDS)
            .then([state = &*conn->state]() {
                if ( ! state->authenticated) state->close->fulfill();
            }).eagerlyEvaluate(nullptr);
        auto ended = conn->network.onDisconnect().exclusiveJoin(kj::mv(closed.promise));
        auto* const raw = conn.get();
        tasks_.add(kj::mv(ended).attach(kj::mv(conn), kj::defer([this, raw]() {
            if (raw->state->authenticated) {
                --transport_.authenticated;
            } else {
                --transport_.unauthenticated;
            }
            std::erase(transport_.live, raw);
        })));
    }

    void taskFailed(kj::Exception&& exception) override {
        spdlog::debug("[capnp-rpc] connection ended with error: {}", exception.getDescription().cStr());
    }

    bridge& shared_;
    credentials const& creds_;
    kj::Timer& timer_;
    transport_state transport_;
    kj::TaskSet tasks_;
};

} // namespace

void run_kj_thread(bridge& shared, credentials creds, std::string bind, uint16_t port,
    exited_fn exited) {
    std::string error;
    try {
        auto io = kj::setupAsyncIo();
        auto& scope = io.waitScope;

        auto address = io.provider->getNetwork()
            .parseAddress(kj::heapString(bind.c_str()), port).wait(scope);
        auto receiver = address->listen();

        // The promise lives on this thread; only its fulfiller is used from the
        // thread that asks to stop. A request made earlier fulfills it at once,
        // here. The callback is destroyed before the fulfiller it uses.
        auto stop = kj::newPromiseAndCrossThreadFulfiller<void>();
        std::stop_callback const on_stop(shared.stop.get_token(),
            [fulfiller = stop.fulfiller.get()] { fulfiller->fulfill(); });
        service svc(shared, creds, io.provider->getTimer());
        auto accepting = svc.accept_loop(*receiver);

        if ( ! shared.post(listening_msg{uint16_t(receiver->getPort())})) {
            KJ_FAIL_REQUIRE("owner mailbox unavailable");
        }

        // Serve until stop is requested. The accept loop only ends by failing,
        // which is then reported instead.
        kj::mv(accepting).exclusiveJoin(kj::mv(stop.promise)).wait(scope);
    } catch (kj::Exception const& e) {
        error = e.getDescription().cStr();
    } catch (std::exception const& e) {
        error = e.what();
    } catch (...) {
        error = "unknown failure";
    }

    // All KJ objects are gone. Last, tell the owner: posted to its strand, which
    // cannot fail, so the owner learns of it even with a full mailbox.
    exited(std::move(error));
}

} // namespace kth::node::capnp_rpc::detail
