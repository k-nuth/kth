// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Behavior of the Cap'n Proto RPC backend through its real transport: a real
// generated client (its own KJ event loop on the test thread) talks over a
// loopback socket to the real server, whose handlers are either a controllable
// fake reader (cancellation, admission, shutdown) or the real chain_reader.

#include <test_helpers.hpp>

#include <atomic>
#include <mutex>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/experimental/channel_error.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>

#include <kth/domain/chain/compact.hpp>
#include <kth/node/capnp_rpc/reader.hpp>
#include <kth/node/capnp_rpc/server.hpp>
#include <kth/node/mining/block_submit.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/p2p_node.hpp>
#include <kth/rpc/v1/chain.capnp.h>

#if ! defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../src/capnp_rpc/bridge.hpp"
#include "sync_harness.hpp"

using namespace kth;
using namespace std::chrono_literals;
namespace crpc = kth::node::capnp_rpc;
namespace v1 = kth::rpc::v1;

namespace {

constexpr char const* test_user = "kth";
constexpr char const* test_password = "s3cret";

hash_digest filled(uint8_t value) {
    hash_digest hash;
    hash.fill(value);
    return hash;
}

// Handlers whose behavior a test controls. Set the std::function members before
// the server starts; counters are readable from the test thread at any time.
struct fake_reader final : crpc::reader {
    explicit fake_reader(::asio::any_io_executor executor)
        : gate(executor, 64) {}

    std::function<crpc::result<crpc::chain_info>()> chain_info = [] {
        return crpc::chain_info{7, 9, filled(0x11)};
    };
    std::function<crpc::result<crpc::block_data>(hash_digest const&)> block = [](hash_digest const&) {
        return crpc::block_data{5, data_chunk{1, 2, 3, 4}};
    };
    std::function<crpc::result<crpc::transaction_data>(hash_digest const&)> transaction = [](hash_digest const&) {
        return crpc::transaction_data{data_chunk{9, 8, 7}, std::nullopt};
    };
    std::function<crpc::result<crpc::submitted_transaction>(data_chunk const&)> submit = [](data_chunk const&) {
        return crpc::submitted_transaction{filled(0x77)};
    };
    std::function<crpc::result<crpc::full_template>()> full = [] {
        return crpc::full_template{};
    };
    std::function<crpc::result<crpc::light_template>()> light = [] {
        return crpc::light_template{};
    };
    std::function<crpc::result<crpc::submitted_block>(data_chunk const&, std::string const&)> block_submit =
        [](data_chunk const&, std::string const&) {
            return crpc::submitted_block{filled(0x55), crpc::block_verdict::accepted, ""};
        };
    std::function<crpc::result<crpc::created_template>()> create_template = [] {
        return crpc::created_template{1, {}, {}};
    };
    std::function<crpc::result<crpc::template_transactions>(uint64_t)> template_txs = [](uint64_t) {
        return crpc::template_transactions{};
    };
    std::function<::asio::awaitable<crpc::result<crpc::wait_next_outcome>>(
        uint64_t, crpc::wait_next_options const&, node::mining::work_bell*)> wait_next;
    std::function<crpc::result<crpc::submitted_block>(uint64_t, crpc::solution_submission const&)> submit_sol =
        [](uint64_t, crpc::solution_submission const&) {
            return crpc::submitted_block{filled(0x55), crpc::block_verdict::accepted, ""};
        };
    std::function<void(uint64_t)> on_release;
    std::atomic<uint64_t> released_count{0};

    // While true each call parks on the gate until released or cancelled.
    std::atomic<bool> hold{false};
    ::asio::experimental::concurrent_channel<void(std::error_code)> gate;
    std::atomic<int> calls{0};
    std::atomic<int> running{0};
    std::atomic<int> cancelled{0};

    void release(int count) {
        for (int i = 0; i < count; ++i) gate.try_send(std::error_code{});
    }

    // A test waiting for the counters to change: told, from the server's
    // threads, through a fulfiller its own event loop waits on.
    std::mutex watch_mutex;
    kj::Own<const kj::CrossThreadPromiseFulfiller<void>> watcher;

    // kj::Own's destructor may throw, which would make this one's looser than
    // the reader it overrides.
    ~fake_reader() noexcept override = default;

    kj::Promise<void> next_change() {
        auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();
        std::lock_guard const lock(watch_mutex);
        watcher = kj::mv(paf.fulfiller);
        return kj::mv(paf.promise);
    }

    void changed() {
        std::lock_guard const lock(watch_mutex);
        if (watcher) {
            watcher->fulfill();
            watcher = nullptr;
        }
    }

    ::asio::awaitable<void> enter() {
        ++calls;
        ++running;
        changed();
        struct leave {
            fake_reader& reader;
            ~leave() { --reader.running; reader.changed(); }
        } on_exit{*this};
        if (hold.load()) {
            try {
                co_await gate.async_receive(::asio::use_awaitable);
            } catch (std::system_error const& error) {
                if (error.code() == ::asio::error::operation_aborted ||
                    error.code() == ::asio::experimental::error::channel_cancelled) {
                    ++cancelled;
                    changed();
                }
                throw;
            }
        }
    }

    ::asio::awaitable<crpc::result<crpc::chain_info>> get_chain_info() override {
        co_await enter();
        co_return chain_info();
    }
    ::asio::awaitable<crpc::result<crpc::block_data>> get_block(hash_digest const& hash) override {
        co_await enter();
        co_return block(hash);
    }
    ::asio::awaitable<crpc::result<crpc::transaction_data>> get_transaction(hash_digest const& hash) override {
        co_await enter();
        co_return transaction(hash);
    }
    ::asio::awaitable<crpc::result<crpc::submitted_transaction>> submit_transaction(data_chunk const& wire) override {
        co_await enter();
        co_return submit(wire);
    }
    ::asio::awaitable<crpc::result<crpc::full_template>> get_block_template() override {
        co_await enter();
        co_return full();
    }
    ::asio::awaitable<crpc::result<crpc::light_template>> get_block_template_light() override {
        co_await enter();
        co_return light();
    }
    // A full submission is told apart from a light one by its empty job.
    ::asio::awaitable<crpc::result<crpc::submitted_block>> submit_block(data_chunk const& wire) override {
        co_await enter();
        co_return block_submit(wire, "");
    }
    ::asio::awaitable<crpc::result<crpc::submitted_block>> submit_block_light(data_chunk const& wire,
            std::string const& job_id) override {
        co_await enter();
        co_return block_submit(wire, job_id);
    }
    ::asio::awaitable<crpc::result<crpc::created_template>> create_new_block() override {
        co_await enter();
        co_return create_template();
    }
    ::asio::awaitable<crpc::result<crpc::template_transactions>> get_template_transactions(
            uint64_t id) override {
        co_await enter();
        co_return template_txs(id);
    }
    ::asio::awaitable<crpc::result<crpc::wait_next_outcome>> wait_next_template(
            uint64_t id, crpc::wait_next_options const& opts,
            node::mining::work_bell* bell) override {
        if (wait_next) {
            co_return co_await wait_next(id, opts, bell);
        }
        co_await enter();
        co_return crpc::wait_next_outcome{std::nullopt};
    }
    ::asio::awaitable<crpc::result<crpc::submitted_block>> submit_solution(
            uint64_t id, crpc::solution_submission const& solution) override {
        co_await enter();
        co_return submit_sol(id, solution);
    }
    void release_template(uint64_t id) override {
        ++released_count;
        if (on_release) on_release(id);
        changed();
    }
};


// The server under test, on its own executor, with the reader injected.
struct harness {
    explicit harness(crpc::limits limits = {}, std::function<void(fake_reader&)> setup = {},
        std::string bind = "127.0.0.1", bool run = true,
        std::function<void(crpc::server_options&)> configure = {})
        : reader(pool.get_executor()) {
        settings.enabled = true;
        settings.bind = std::move(bind);
        settings.port = 0;
        settings.user = test_user;
        settings.password = test_password;
        if (setup) setup(reader);
        crpc::server_options options;
        options.limits = limits;
        options.on_listening = [this](uint16_t bound) { listening.set_value(bound); };
        if (configure) configure(options);
        server = std::make_unique<crpc::server>(settings, reader, pool.get_executor(), options);
        if (run) start();
    }

    void start() {
        finished = ::asio::co_spawn(pool, server->run(), ::asio::use_future);
    }

    uint16_t port() {
        REQUIRE(bound.wait_for(10s) == std::future_status::ready);
        return bound.get();
    }

    // Stop and require that run() joins everything in bounded time.
    bool stop_and_join() {
        server->stop();
        if ( ! finished.valid()) return true;
        if (finished.wait_for(15s) != std::future_status::ready) return false;
        finished.get();
        return true;
    }

    ~harness() {
        if (server) {
            server->stop();
            if (finished.valid()) finished.wait_for(15s);
        }
        pool.join();
    }

    ::asio::thread_pool pool{2};
    node::rpc_settings settings;
    fake_reader reader;
    std::promise<uint16_t> listening;
    std::shared_future<uint16_t> bound = listening.get_future().share();
    std::unique_ptr<crpc::server> server;
    std::future<void> finished;
};

// One KJ event loop per thread: all clients of a test share it.
struct kj_env {
    kj::AsyncIoContext io = kj::setupAsyncIo();

    template <typename T>
    T wait(kj::Promise<T>&& promise) {
        return io.provider->getTimer()
            .timeoutAfter(10 * kj::SECONDS, kj::mv(promise)).wait(io.waitScope);
    }

    void sleep(std::chrono::milliseconds time) {
        io.provider->getTimer().afterDelay(time.count() * kj::MILLISECONDS).wait(io.waitScope);
    }
};

// A client queues its calls and only writes them while its event loop runs, so
// waiting for the server to observe something runs that loop meanwhile, until
// the reader reports a change (env.wait bounds each wait).
bool eventually(kj_env& env, fake_reader& reader, std::function<bool()> const& condition) {
    while (true) {
        auto change = reader.next_change();
        if (condition()) return true;
        if (kj::runCatchingExceptions([&] { env.wait(kj::mv(change)); }) != nullptr) {
            return condition();
        }
    }
}

struct client {
    client(kj_env& env, uint16_t port)
        : env(env)
        , stream(env.wait(env.io.provider->getNetwork()
              .parseAddress("127.0.0.1", port)
              .then([](kj::Own<kj::NetworkAddress> address) { return address->connect(); })))
        , rpc(*stream)
        , gateway(rpc.bootstrap().castAs<v1::Gateway>()) {}

    // Returns the capability, or null with the error code recorded.
    kj::Maybe<v1::Chain::Client> login(char const* name = test_user, char const* secret = test_password) {
        auto request = gateway.loginRequest();
        request.setUser(name);
        request.setPassword(secret);
        auto response = env.wait(request.send());
        auto result = response.getResult();
        if (result.isChain()) return result.getChain();
        last_error = result.getError().getCode();
        return nullptr;
    }

    // Waits for the server to close this connection.
    bool disconnected() {
        return kj::runCatchingExceptions([&] { env.wait(rpc.onDisconnect()); }) == nullptr;
    }

    v1::Chain::Client chain() {
        KJ_IF_MAYBE(chain, login()) { return *chain; }
        throw std::runtime_error("login failed");
    }

    kj_env& env;
    kj::Own<kj::AsyncIoStream> stream;
    capnp::TwoPartyClient rpc;
    v1::Gateway::Client gateway;
    v1::ErrorCode last_error = v1::ErrorCode::INTERNAL;
};

kj::ArrayPtr<kj::byte const> bytes(hash_digest const& hash) {
    return kj::arrayPtr(reinterpret_cast<kj::byte const*>(hash.data()), hash.size());
}

auto block_request(v1::Chain::Client& chain, hash_digest const& hash) {
    auto request = chain.getBlockRequest();
    request.setHash(bytes(hash));
    return request;
}

auto submit_request(v1::Chain::Client& chain, data_chunk const& wire) {
    auto request = chain.submitTransactionRequest();
    request.setWire(kj::arrayPtr(wire.data(), wire.size()));
    return request;
}

// True if the promise fails with a transport exception (closed connection...).
template <typename P>
bool transport_fails(kj_env& env, P&& promise) {
    return kj::runCatchingExceptions([&] { env.wait(kj::mv(promise)); }) != nullptr;
}

} // namespace

TEST_CASE("capnp rpc returns typed chain info, blocks and transactions", "[capnp rpc]") {
    harness node({}, [](fake_reader& reader) {
        reader.block = [](hash_digest const&) {
            return crpc::block_data{123, data_chunk{0xde, 0xad, 0xbe, 0xef}};
        };
        reader.transaction = [](hash_digest const& hash) -> crpc::result<crpc::transaction_data> {
            if (hash == filled(0xcc)) {
                return crpc::transaction_data{data_chunk{1, 2}, crpc::transaction_data::confirmed_position{40, 3}};
            }
            return crpc::transaction_data{data_chunk{9, 8, 7}, std::nullopt};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    {
        auto response = env.wait(chain.getChainInfoRequest().send());
        auto result = response.getResult();
        REQUIRE(result.isOk());
        CHECK(result.getOk().getBlockHeight() == 7);
        CHECK(result.getOk().getHeaderHeight() == 9);
        auto best = result.getOk().getBestBlockHash();
        REQUIRE(best.size() == 32);
        CHECK(std::vector<uint8_t>(best.begin(), best.end()) ==
              std::vector<uint8_t>(32, 0x11));
    }
    {
        auto response = env.wait(block_request(chain, filled(0xab)).send());
        auto result = response.getResult();
        REQUIRE(result.isOk());
        CHECK(result.getOk().getHeight() == 123);
        CHECK(result.getOk().getHash().size() == 32);
        CHECK(result.getOk().getHash()[0] == 0xab);
        auto wire = result.getOk().getWire();
        CHECK(std::vector<uint8_t>(wire.begin(), wire.end()) ==
              std::vector<uint8_t>{0xde, 0xad, 0xbe, 0xef});
    }
    {
        auto mempool = chain.getTransactionRequest();
        mempool.setHash(bytes(filled(0xaa)));
        auto response = env.wait(mempool.send());
        REQUIRE(response.getResult().isOk());
        CHECK(response.getResult().getOk().getLocation().isMempool());
        CHECK(response.getResult().getOk().getWire().size() == 3);

        auto confirmed = chain.getTransactionRequest();
        confirmed.setHash(bytes(filled(0xcc)));
        auto second = env.wait(confirmed.send());
        REQUIRE(second.getResult().isOk());
        REQUIRE(second.getResult().getOk().getLocation().isConfirmed());
        CHECK(second.getResult().getOk().getLocation().getConfirmed().getBlockHeight() == 40);
        CHECK(second.getResult().getOk().getLocation().getConfirmed().getIndex() == 3);
    }
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc reports malformed hashes without calling the handler", "[capnp rpc]") {
    harness node;
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    for (size_t size : {size_t{0}, size_t{31}, size_t{33}, size_t{1000}}) {
        std::vector<kj::byte> bad(size, 0x01);
        auto block = chain.getBlockRequest();
        block.setHash(kj::arrayPtr(bad.data(), bad.size()));
        auto response = env.wait(block.send());
        REQUIRE(response.getResult().isError());
        CHECK(response.getResult().getError().getCode() == v1::ErrorCode::INVALID_ARGUMENT);
        CHECK(std::string(response.getResult().getError().getMessage().cStr()).find("32 bytes") != std::string::npos);

        auto transaction = chain.getTransactionRequest();
        transaction.setHash(kj::arrayPtr(bad.data(), bad.size()));
        auto second = env.wait(transaction.send());
        REQUIRE(second.getResult().isError());
        CHECK(second.getResult().getError().getCode() == v1::ErrorCode::INVALID_ARGUMENT);
    }
    CHECK(node.reader.calls == 0);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc maps handler failures, missing objects and exceptions explicitly", "[capnp rpc]") {
    harness node({}, [](fake_reader& reader) {
        reader.block = [](hash_digest const& hash) -> crpc::result<crpc::block_data> {
            if (hash == filled(0x01)) {
                return std::unexpected(crpc::failure{crpc::status::not_found, "no such block"});
            }
            if (hash == filled(0x02)) {
                return std::unexpected(crpc::failure{crpc::status::unavailable, "node is stopping"});
            }
            throw std::runtime_error("database path /secret/location corrupt");
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    auto check = [&](hash_digest const& hash, v1::ErrorCode code) {
        auto response = env.wait(block_request(chain, hash).send());
        REQUIRE(response.getResult().isError());
        CHECK(response.getResult().getError().getCode() == code);
        return std::string(response.getResult().getError().getMessage().cStr());
    };
    CHECK(check(filled(0x01), v1::ErrorCode::NOT_FOUND) == "no such block");
    CHECK(check(filled(0x02), v1::ErrorCode::UNAVAILABLE) == "node is stopping");
    // An exception is an internal error and must not leak its text to the peer.
    CHECK(check(filled(0x03), v1::ErrorCode::INTERNAL) == "internal error");

    // The connection and its capability survive failed calls.
    auto info = env.wait(chain.getChainInfoRequest().send());
    CHECK(info.getResult().isOk());
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc refuses results above the response limit", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_payload_bytes = 1024;
    harness node(limits, [](fake_reader& reader) {
        reader.block = [](hash_digest const&) {
            return crpc::block_data{1, data_chunk(2048, 0x55)};
        };
        reader.transaction = [](hash_digest const&) {
            return crpc::transaction_data{data_chunk(1024, 0x55), std::nullopt};   // exactly at the limit
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    auto too_big = env.wait(block_request(chain, filled(1)).send());
    REQUIRE(too_big.getResult().isError());
    CHECK(too_big.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);

    auto request = chain.getTransactionRequest();
    request.setHash(bytes(filled(2)));
    auto fits = env.wait(request.send());
    CHECK(fits.getResult().isOk());
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc requires login and closes after repeated failures", "[capnp rpc]") {
    harness node;
    kj_env env;
    {
        client c(env, node.port());
        CHECK(c.login("kth", "wrong") == nullptr);
        CHECK(c.last_error == v1::ErrorCode::UNAUTHENTICATED);
        CHECK(c.login("other", test_password) == nullptr);
        // A right login after fewer failures than the limit still works.
        CHECK(c.login() != nullptr);
    }
    client c(env, node.port());
    for (int attempt = 0; attempt < 3; ++attempt) {
        CHECK(c.login("kth", "wrong") == nullptr);
        CHECK(c.last_error == v1::ErrorCode::UNAUTHENTICATED);
    }
    REQUIRE(c.disconnected());
    auto request = c.gateway.loginRequest();
    request.setUser(test_user);
    request.setPassword(test_password);
    CHECK(transport_fails(env, request.send()));
    CHECK(node.reader.calls == 0);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc closes connections that do not log in in time", "[capnp rpc]") {
    crpc::limits limits;
    limits.login_timeout = 200ms;
    harness node(limits);
    kj_env env;

    client idle(env, node.port());
    client active(env, node.port());
    auto chain = active.chain();
    REQUIRE(idle.disconnected());

    auto request = idle.gateway.loginRequest();
    request.setUser(test_user);
    request.setPassword(test_password);
    CHECK(transport_fails(env, request.send()));
    // A connection that logged in before the deadline is unaffected.
    CHECK(env.wait(chain.getChainInfoRequest().send()).getResult().isOk());
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc drops oversized requests", "[capnp rpc]") {
    harness node;
    kj_env env;
    client c(env, node.port());
    auto request = c.gateway.loginRequest();
    request.setUser(test_user);
    std::string huge(2 * crpc::limits{}.max_request_bytes, 'x');
    request.setPassword(huge.c_str());
    CHECK(transport_fails(env, request.send()));
    // The server is still serving others.
    client other(env, node.port());
    CHECK(other.login() != nullptr);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc hands a submitted transaction to the handler and reports each refusal with its own code", "[capnp rpc]") {
    // The handler answers by the first byte it is given, and keeps what it got.
    std::mutex seen_mutex;
    std::vector<data_chunk> seen;
    harness node({}, [&](fake_reader& reader) {
        reader.submit = [&](data_chunk const& wire) -> crpc::result<crpc::submitted_transaction> {
            {
                std::lock_guard const lock(seen_mutex);
                seen.push_back(wire);
            }
            auto const refuse = [](crpc::status code, char const* why) {
                return std::unexpected(crpc::failure{code, why});
            };
            if (wire.empty()) return refuse(crpc::status::invalid_argument, "not a transaction");
            switch (wire.front()) {
                case 1: return refuse(crpc::status::missing_inputs, "missing inputs");
                case 2: return refuse(crpc::status::already_in_chain, "in a block");
                case 3: return refuse(crpc::status::mempool_conflict, "conflict");
                case 4: return refuse(crpc::status::rejected, "fee too low");
                case 5: return refuse(crpc::status::unavailable, "node is stopping");
                default: return crpc::submitted_transaction{filled(wire.front())};
            }
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    // Accepted: the hash the handler answered, 32 bytes as given.
    data_chunk const accepted{0x5a, 0x01, 0x02, 0x03};
    {
        auto response = env.wait(submit_request(chain, accepted).send());
        auto result = response.getResult();
        REQUIRE(result.isOk());
        auto hash = result.getOk().getHash();
        CHECK(std::vector<uint8_t>(hash.begin(), hash.end()) == std::vector<uint8_t>(32, 0x5a));
    }

    auto refused = [&](data_chunk const& wire) {
        auto response = env.wait(submit_request(chain, wire).send());
        REQUIRE(response.getResult().isError());
        return std::pair{response.getResult().getError().getCode(),
            std::string(response.getResult().getError().getMessage().cStr())};
    };
    CHECK(refused({}) == std::pair{v1::ErrorCode::INVALID_ARGUMENT, std::string("not a transaction")});
    CHECK(refused({1}) == std::pair{v1::ErrorCode::MISSING_INPUTS, std::string("missing inputs")});
    CHECK(refused({2}) == std::pair{v1::ErrorCode::ALREADY_IN_CHAIN, std::string("in a block")});
    CHECK(refused({3}) == std::pair{v1::ErrorCode::MEMPOOL_CONFLICT, std::string("conflict")});
    CHECK(refused({4}) == std::pair{v1::ErrorCode::REJECTED, std::string("fee too low")});
    CHECK(refused({5}) == std::pair{v1::ErrorCode::UNAVAILABLE, std::string("node is stopping")});

    // Every call reached the handler with the bytes the client sent.
    {
        std::lock_guard const lock(seen_mutex);
        REQUIRE(seen.size() == 7);
        CHECK(seen[0] == accepted);
        CHECK(seen[1].empty());
        CHECK(seen[4] == data_chunk{3});
    }
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc takes a transaction of the largest size and drops a request above the limit", "[capnp rpc]") {
    std::atomic<size_t> received{0};
    harness node({}, [&](fake_reader& reader) {
        reader.submit = [&](data_chunk const& wire) {
            received = wire.size();
            return crpc::submitted_transaction{filled(0x77)};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    // The largest transaction consensus allows fits the default request limit.
    data_chunk const largest(max_tx_size, 0x6a);
    auto response = env.wait(submit_request(chain, largest).send());
    CHECK(response.getResult().isOk());
    CHECK(received == max_tx_size);

    // Past the limit the message is not read: the connection is closed.
    data_chunk const beyond(crpc::limits{}.max_request_bytes + 1, 0x6a);
    CHECK(transport_fails(env, submit_request(chain, beyond).send()));
    CHECK(node.reader.calls == 1);
    client other(env, node.port());
    CHECK(other.login() != nullptr);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc bounds and cancels submissions like any other call", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_in_flight = 1;
    limits.max_in_flight_per_connection = 1;
    harness node(limits, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();
    data_chunk const wire{0x01, 0x02};

    {
        auto held = submit_request(chain, wire).send();
        REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));
        // The only slot is taken: refused at once, and never handed over.
        auto refused = env.wait(submit_request(chain, wire).send());
        REQUIRE(refused.getResult().isError());
        CHECK(refused.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);
        CHECK(node.reader.calls == 1);
    }   // promise dropped: the handler is cancelled at its owner

    REQUIRE(eventually(env, node.reader, [&] { return node.reader.cancelled == 1; }));
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 0; }));

    // The slot came back.
    node.reader.hold = false;
    CHECK(eventually(env, node.reader, [&] {
        return env.wait(submit_request(chain, wire).send()).getResult().isOk();
    }));
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc bounds calls in flight without queueing", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_in_flight = 2;
    limits.max_in_flight_per_connection = 2;
    harness node(limits, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    auto first = block_request(chain, filled(1)).send();
    auto second = block_request(chain, filled(2)).send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 2; }));

    // Over the bound: answered at once, explicitly, while the others still wait.
    auto third = env.wait(block_request(chain, filled(3)).send());
    REQUIRE(third.getResult().isError());
    CHECK(third.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);
    CHECK(node.reader.calls == 2);

    node.reader.release(2);
    CHECK(env.wait(kj::mv(first)).getResult().isOk());
    CHECK(env.wait(kj::mv(second)).getResult().isOk());

    // Slots come back once the work is done.
    node.reader.hold = false;
    CHECK(eventually(env, node.reader, [&] {
        return env.wait(block_request(chain, filled(4)).send()).getResult().isOk();
    }));
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc limits one connection so others keep their slots", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_in_flight = 4;
    limits.max_in_flight_per_connection = 1;
    harness node(limits, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    client a(env, node.port());
    client b(env, node.port());
    auto chain_a = a.chain();
    auto chain_b = b.chain();

    auto held = block_request(chain_a, filled(1)).send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));
    auto refused = env.wait(block_request(chain_a, filled(2)).send());
    REQUIRE(refused.getResult().isError());
    CHECK(refused.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);

    auto other = block_request(chain_b, filled(3)).send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 2; }));
    node.reader.release(2);
    CHECK(env.wait(kj::mv(held)).getResult().isOk());
    CHECK(env.wait(kj::mv(other)).getResult().isOk());
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc refuses logins above the connection limit", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_connections = 1;
    harness node(limits);
    kj_env env;
    client first(env, node.port());
    auto chain = first.chain();

    // Connected, but a second logged-in client is refused and closed.
    client second(env, node.port());
    CHECK(second.login() == nullptr);
    CHECK(second.last_error == v1::ErrorCode::RESOURCE_EXHAUSTED);
    REQUIRE(second.disconnected());
    CHECK(env.wait(chain.getChainInfoRequest().send()).getResult().isOk());

    // Logging in again on the same connection is not one more client.
    CHECK(first.login() != nullptr);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc releases a connection's state when it closes, logged in or not", "[capnp rpc]") {
    std::promise<void> released;
    auto const done = released.get_future();
    harness node({}, {}, "127.0.0.1", true, [&released](crpc::server_options& options) {
        options.on_connection_released = [&released] { released.set_value(); };
    });
    {
        kj_env env;
        client c(env, node.port());
        // Logged in twice: one capability, held by the client until it goes.
        auto chain = c.chain();
        CHECK(c.login() != nullptr);
        CHECK(env.wait(chain.getChainInfoRequest().send()).getResult().isOk());
    }
    // The client and its connection are gone: so is the state, and the
    // capability the server cached for its logins does not keep it.
    CHECK(done.wait_for(5s) == std::future_status::ready);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc keeps connections that do not log in apart from those that did", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_unauthenticated = 1;
    harness node(limits);
    kj_env env;
    client logged(env, node.port());
    auto chain = logged.chain();

    // One connection waiting to log in takes the only such slot; the next is
    // closed at once.
    client idle(env, node.port());
    // A round trip: the server has taken the connection.
    CHECK(idle.login("kth", "wrong") == nullptr);
    client refused(env, node.port());
    REQUIRE(refused.disconnected());
    // Whoever had logged in is not kept out by them.
    CHECK(env.wait(chain.getChainInfoRequest().send()).getResult().isOk());
    // And the waiting one can still log in, which frees its slot.
    CHECK(idle.login() != nullptr);
    client next(env, node.port());
    CHECK(next.login() != nullptr);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc reads only max_block_reads blocks at once", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_block_reads = 1;
    harness node(limits, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    auto first = block_request(chain, filled(0x01)).send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));
    // One block is being read: the next is refused, not queued behind it.
    auto refused = env.wait(block_request(chain, filled(0x02)).send());
    REQUIRE(refused.getResult().isError());
    CHECK(refused.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);
    // Other calls are not held up by it.
    auto info = chain.getChainInfoRequest().send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 2; }));
    node.reader.release(2);
    CHECK(env.wait(kj::mv(first)).getResult().isOk());
    CHECK(env.wait(kj::mv(info)).getResult().isOk());
    // And the slot is free again.
    auto again = block_request(chain, filled(0x03)).send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));
    node.reader.release(1);
    CHECK(env.wait(kj::mv(again)).getResult().isOk());
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc cancels the handler when the client drops a call", "[capnp rpc]") {
    crpc::limits limits;
    limits.max_in_flight = 1;
    limits.max_in_flight_per_connection = 1;
    harness node(limits, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    {
        auto call = block_request(chain, filled(1)).send();
        REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));
    }   // promise dropped: Finish is sent

    REQUIRE(eventually(env, node.reader, [&] { return node.reader.cancelled == 1; }));
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 0; }));

    // The single slot was handed back: the next call is admitted and served.
    node.reader.hold = false;
    CHECK(eventually(env, node.reader, [&] {
        return env.wait(block_request(chain, filled(2)).send()).getResult().isOk();
    }));
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc cancels running work when the connection closes", "[capnp rpc]") {
    harness node({}, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    {
        client c(env, node.port());
        auto chain = c.chain();
        auto call = block_request(chain, filled(1)).send();
        REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));
    }   // client and connection destroyed with the call outstanding

    CHECK(eventually(env, node.reader, [&] { return node.reader.cancelled == 1; }));
    CHECK(eventually(env, node.reader, [&] { return node.reader.running == 0; }));
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc stop before run starts nothing", "[capnp rpc]") {
    harness node({}, {}, "127.0.0.1", /*run*/ false);
    node.server->stop();
    node.start();
    REQUIRE(node.finished.wait_for(5s) == std::future_status::ready);
    node.finished.get();
    CHECK(node.reader.calls == 0);
    CHECK(node.bound.wait_for(0s) != std::future_status::ready);
}

TEST_CASE("capnp rpc shutdown joins running operations and closes clients", "[capnp rpc]") {
    harness node({}, [](fake_reader& reader) { reader.hold = true; });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();
    auto call = block_request(chain, filled(1)).send();
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.running == 1; }));

    REQUIRE(node.stop_and_join());

    // The operation was cancelled at its owner, and the client was not left
    // waiting: its call ends (either with an error result or a closed connection).
    CHECK(node.reader.cancelled == 1);
    CHECK(node.reader.running == 0);
    bool answered_ok = false;
    kj::runCatchingExceptions([&] { answered_ok = env.wait(kj::mv(call)).getResult().isOk(); });
    CHECK( ! answered_ok);
    // Nobody can connect any more.
    CHECK_THROWS(client(env, node.port()));
}

TEST_CASE("capnp rpc refuses to bind a non-loopback address", "[capnp rpc]") {
    harness node({}, {}, "0.0.0.0");
    REQUIRE(node.finished.wait_for(5s) == std::future_status::ready);
    node.finished.get();
    CHECK(node.bound.wait_for(0s) != std::future_status::ready);
}

TEST_CASE("capnp rpc serves the real chain through chain_reader", "[capnp rpc]") {
    test::chain_fixture fixture("capnp_rpc_real_chain");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    // Three blocks connected through the node's own path, so that heights, the
    // header index and the flat-file block store are all really populated.
    auto const genesis = domain::chain::block::genesis_regtest();
    auto const base_time = uint32_t(zulu_time()) - (3 + 30) * test::block_spacing;
    std::vector<domain::chain::block> trunk;
    auto previous = genesis.hash();
    for (uint32_t height = 1; height <= 3; ++height) {
        trunk.push_back(test::mine_block(previous, height, base_time + height * test::block_spacing, 0, {}, 0));
        previous = trunk.back().hash();
    }
    REQUIRE(fixture.organizer().add_headers(test::headers_of(trunk)).headers_added == 3);
    test::persist_headers(fixture, trunk, 1);
    test::connect_bodies(fixture, trunk, 1);

    crpc::chain_reader reader(fixture.chain());
    ::asio::thread_pool pool(2);
    node::rpc_settings settings;
    settings.enabled = true;
    settings.port = 0;
    settings.user = test_user;
    settings.password = test_password;
    std::promise<uint16_t> listening;
    crpc::server_options options;
    options.on_listening = [&](uint16_t port) { listening.set_value(port); };
    crpc::server server(settings, reader, pool.get_executor(), options);
    auto finished = ::asio::co_spawn(pool, server.run(), ::asio::use_future);
    auto ready = listening.get_future();
    REQUIRE(ready.wait_for(10s) == std::future_status::ready);

    kj_env env;
    client c(env, ready.get());
    auto chain = c.chain();

    auto info = env.wait(chain.getChainInfoRequest().send());
    REQUIRE(info.getResult().isOk());
    CHECK(info.getResult().getOk().getBlockHeight() == 3);
    CHECK(info.getResult().getOk().getHeaderHeight() >= 3);
    auto best = info.getResult().getOk().getBestBlockHash();
    REQUIRE(best.size() == 32);
    auto const tip = trunk.back().hash();
    CHECK(std::equal(best.begin(), best.end(), tip.begin()));

    // The exact bytes the node stored, at the right height.
    auto block = env.wait(block_request(chain, trunk[1].hash()).send());
    REQUIRE(block.getResult().isOk());
    CHECK(block.getResult().getOk().getHeight() == 2);
    auto wire = block.getResult().getOk().getWire();
    auto const expected = to_data_chunk(trunk[1]);
    CHECK(std::vector<uint8_t>(wire.begin(), wire.end()) ==
          std::vector<uint8_t>(expected.begin(), expected.end()));

    // Not on this chain at all.
    auto unknown = env.wait(block_request(chain, filled(0x42)).send());
    REQUIRE(unknown.getResult().isError());
    CHECK(unknown.getResult().getError().getCode() == v1::ErrorCode::NOT_FOUND);

    // No transaction index and an empty mempool: explicit notFound.
    auto missing_tx = chain.getTransactionRequest();
    missing_tx.setHash(bytes(trunk[1].transactions().front().hash()));
    auto tx = env.wait(missing_tx.send());
    REQUIRE(tx.getResult().isError());
    CHECK(tx.getResult().getError().getCode() == v1::ErrorCode::NOT_FOUND);

    server.stop();
    REQUIRE(finished.wait_for(15s) == std::future_status::ready);
    finished.get();
    pool.join();
}

TEST_CASE("capnp rpc submits transactions to the real mempool and says why one is not admitted", "[capnp rpc]") {
    test::chain_fixture fixture("capnp_rpc_submit_transaction");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());

    auto connect = [&](std::vector<domain::chain::block> const& blocks, uint32_t start_height) {
        auto const added = fixture.organizer().add_headers(test::headers_of(blocks));
        REQUIRE(added.headers_added == blocks.size());
        test::persist_headers(fixture, blocks, start_height);
        test::connect_bodies(fixture, blocks, start_height);
    };

    // A hundred connected blocks, so the coinbase of block 1 has matured.
    constexpr uint32_t trunk_len = 100;
    auto const base_time = uint32_t(zulu_time()) - (trunk_len + 30) * test::block_spacing;
    auto const block_time = [&](uint32_t height) { return base_time + height * test::block_spacing; };
    std::vector<domain::chain::block> trunk;
    auto previous = domain::chain::block::genesis_regtest().hash();
    for (uint32_t height = 1; height <= trunk_len; ++height) {
        trunk.push_back(test::mine_block(previous, height, block_time(height), 0, {}, 0));
        previous = trunk.back().hash();
    }
    connect(trunk, 1);
    REQUIRE(fixture.chain().chain_view()->connected_tip_height == trunk_len);

    crpc::chain_reader reader(fixture.chain());
    ::asio::thread_pool pool(2);
    node::rpc_settings settings;
    settings.enabled = true;
    settings.port = 0;
    settings.user = test_user;
    settings.password = test_password;
    std::promise<uint16_t> listening;
    crpc::server_options options;
    options.on_listening = [&](uint16_t port) { listening.set_value(port); };
    crpc::server server(settings, reader, pool.get_executor(), options);
    auto finished = ::asio::co_spawn(pool, server.run(), ::asio::use_future);
    auto ready = listening.get_future();
    REQUIRE(ready.wait_for(10s) == std::future_status::ready);

    kj_env env;
    client c(env, ready.get());
    auto chain = c.chain();

    // The answer to a submission: the hash the mempool holds, or the error code.
    struct outcome {
        bool ok;
        hash_digest hash;
        v1::ErrorCode code;
        std::string message;
    };
    auto const submit_wire = [&](data_chunk const& wire) {
        auto response = env.wait(submit_request(chain, wire).send());
        auto result = response.getResult();
        if (result.isOk()) {
            auto hash = result.getOk().getHash();
            REQUIRE(hash.size() == 32);
            outcome out{true, {}, v1::ErrorCode::INTERNAL, {}};
            std::copy(hash.begin(), hash.end(), out.hash.begin());
            return out;
        }
        return outcome{false, {}, result.getError().getCode(),
            std::string(result.getError().getMessage().cStr())};
    };
    auto const submit = [&](domain::chain::transaction const& tx) {
        return submit_wire(to_data_chunk(tx, /*wire*/ true));
    };
    auto const& mempool = fixture.chain().mempool_ref();
    auto const flags = fixture.chain().chain_settings().enabled_flags();

    // Two spends of the same matured coinbase.
    auto const& coinbase = trunk.front().transactions().front();
    auto const funds = coinbase.outputs()[0].value();
    auto const payment = test::spend_p2pkh(coinbase, 0, funds - 1000, flags);
    auto const rival = test::spend_p2pkh(coinbase, 0, funds - 2000, flags);
    REQUIRE(payment.hash() != rival.hash());

    // Bytes that are not exactly one transaction never reach the mempool.
    auto trailing = to_data_chunk(payment, /*wire*/ true);
    trailing.push_back(0x00);
    for (auto const& bad : {data_chunk{}, data_chunk{0x00}, data_chunk(64, 0xff), trailing}) {
        auto const answer = submit_wire(bad);
        CHECK( ! answer.ok);
        CHECK(answer.code == v1::ErrorCode::INVALID_ARGUMENT);
    }
    CHECK(mempool.size() == 0);

    // A spend of an output neither the chain nor the mempool holds.
    hash_digest unknown{};
    unknown[0] = 0x01;
    domain::chain::input::list ins;
    ins.emplace_back(domain::chain::output_point{unknown, 0}, domain::chain::script{}, 0xffffffffu);
    domain::chain::output::list outs;
    outs.emplace_back(1000u, test::miner_script(), domain::chain::token_data_opt{});
    outs.emplace_back(1000u, test::miner_script(), domain::chain::token_data_opt{});
    domain::chain::transaction const orphan{2u, 0u, std::move(ins), std::move(outs)};
    CHECK(submit(orphan).code == v1::ErrorCode::MISSING_INPUTS);
    CHECK(mempool.size() == 0);

    // Admitted, with its hash; and the hash again for the transaction the
    // mempool already holds.
    auto const first = submit(payment);
    REQUIRE(first.ok);
    CHECK(first.hash == payment.hash());
    CHECK(mempool.contains(payment.hash()));
    auto const again = submit(payment);
    REQUIRE(again.ok);
    CHECK(again.hash == payment.hash());
    CHECK(mempool.size() == 1);

    // Another spend of a coin a pooled transaction spends.
    auto const conflict = submit(rival);
    CHECK( ! conflict.ok);
    CHECK(conflict.code == v1::ErrorCode::MEMPOOL_CONFLICT);
    CHECK(mempool.size() == 1);
    CHECK( ! mempool.contains(rival.hash()));

    // A transaction the node refuses on its merits: a spend of a coinbase that
    // has not matured, and a coinbase.
    auto const& young = trunk.back().transactions().front();
    auto const premature = submit(test::spend_p2pkh(young, 0, young.outputs()[0].value() - 1000, flags));
    CHECK( ! premature.ok);
    CHECK(premature.code == v1::ErrorCode::REJECTED);
    CHECK(premature.message == code(error::coinbase_maturity).message());
    CHECK(submit(test::coinbase_tx(trunk_len + 3, 7, 1000)).code == v1::ErrorCode::REJECTED);
    CHECK(mempool.size() == 1);

    // A block confirms the payment. Its output is unspent: the chain holds it.
    std::vector<domain::chain::block> const confirming{
        test::mine_block(previous, trunk_len + 1, block_time(trunk_len + 1), 0, {payment}, 0)};
    connect(confirming, trunk_len + 1);
    REQUIRE(fixture.chain().chain_view()->connected_tip_height == trunk_len + 1);
    CHECK(submit(payment).code == v1::ErrorCode::ALREADY_IN_CHAIN);
    CHECK( ! submit(payment).ok);
    // The rival's coin is spent now, and no block holds the rival.
    CHECK(submit(rival).code == v1::ErrorCode::MISSING_INPUTS);
    // A coinbase a block holds is in the chain all the same.
    CHECK(submit(trunk[1].transactions().front()).code == v1::ErrorCode::ALREADY_IN_CHAIN);

    server.stop();
    REQUIRE(finished.wait_for(15s) == std::future_status::ready);
    finished.get();
    pool.join();
}

TEST_CASE("capnp rpc maps a confirmed transaction as (tx, index, height)", "[capnp rpc]") {
    // fetch_transaction returns (transaction, index, height); both numbers are
    // size_t, so a swap would compile. Distinct values make one visible.
    auto const genesis = domain::chain::block::genesis_regtest();
    auto tx = std::make_shared<domain::message::transaction const>(genesis.transactions().front());
    std::tuple<std::shared_ptr<domain::message::transaction const>, size_t, size_t> const confirmed{
        tx, /*index*/ 3, /*height*/ 40};

    auto const mapped = crpc::to_transaction_data(confirmed);
    REQUIRE(mapped.confirmed.has_value());
    CHECK(mapped.confirmed->index == 3);
    CHECK(mapped.confirmed->block_height == 40);
    CHECK(mapped.wire == to_data_chunk(*tx, /*wire*/ true));
}

TEST_CASE("capnp rpc bridge never blocks on a full mailbox and keeps admission until release", "[capnp rpc]") {
    ::asio::thread_pool pool(1);
    crpc::limits limits;
    limits.max_in_flight = 1;
    crpc::detail::bridge shared(pool.get_executor(), limits);

    // Admission: one regular slot, one waiter slot, one template slot.
    CHECK(shared.try_admit());
    CHECK( ! shared.try_admit());
    shared.release();
    CHECK(shared.try_admit());
    shared.release();

    crpc::limits tight;
    tight.max_in_flight = 1;
    tight.max_waiters = 1;
    tight.max_templates = 1;
    crpc::detail::bridge tight_bridge(pool.get_executor(), tight);
    CHECK(tight_bridge.try_admit_waiter());
    CHECK( ! tight_bridge.try_admit_waiter());
    tight_bridge.release_waiter();
    CHECK(tight_bridge.try_admit_template());
    CHECK( ! tight_bridge.try_admit_template());
    tight_bridge.release_template_slot();

    // The mailbox is bounded and post() reports "full" instead of waiting; the
    // one-off wake/cancel messages are the ones allowed to be lost.
    size_t accepted = 0;
    while (shared.post(crpc::detail::cancel_msg{accepted})) {
        REQUIRE(++accepted < 1000);
    }
    CHECK(accepted == 2 * (limits.max_in_flight + limits.max_waiters) + limits.max_templates + 16);
    CHECK( ! shared.post(crpc::detail::wake_msg{}));
    pool.join();
}

namespace {

#if ! defined(_WIN32)
struct temp_dir {
    temp_dir() {
        static std::atomic<int> counter{0};
        path = std::filesystem::temp_directory_path() /
            ("kth_capnp_cookie_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::filesystem::create_directories(path);
    }
    ~temp_dir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

std::string slurp(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream out;
    out << in.rdbuf();
    return out.str();
}

unsigned mode_of(std::filesystem::path const& path) {
    struct stat info {};
    REQUIRE(::lstat(path.c_str(), &info) == 0);
    return info.st_mode & 07777;
}

// A server with no configured credentials, so it generates a cookie.
struct cookie_node {
    explicit cookie_node(std::filesystem::path cookie_path)
        : reader(pool.get_executor()) {
        settings.enabled = true;
        settings.port = 0;
        crpc::server_options options;
        options.cookie_path = std::move(cookie_path);
        options.on_listening = [this](uint16_t port) { listening.set_value(port); };
        server = std::make_unique<crpc::server>(settings, reader, pool.get_executor(), options);
        finished = ::asio::co_spawn(pool, server->run(), ::asio::use_future);
    }
    ~cookie_node() {
        server->stop();
        if (finished.valid()) finished.wait_for(15s);
        pool.join();
    }
    ::asio::thread_pool pool{2};
    node::rpc_settings settings;
    fake_reader reader;
    std::promise<uint16_t> listening;
    std::unique_ptr<crpc::server> server;
    std::future<void> finished;
};
#endif

} // namespace

#if ! defined(_WIN32)
TEST_CASE("capnp rpc writes the generated cookie privately and authenticates with it", "[capnp rpc][cookie]") {
    temp_dir dir;
    auto const cookie = dir.path / ".cookie";
    // A stale, world-readable cookie must be replaced, not reused or chmod-raced.
    { std::ofstream(cookie) << "stale"; }
    ::chmod(cookie.c_str(), 0644);

    cookie_node node(cookie);
    auto ready = node.listening.get_future();
    REQUIRE(ready.wait_for(10s) == std::future_status::ready);

    CHECK(mode_of(cookie) == 0600);
    auto const text = slurp(cookie);
    REQUIRE(text.rfind("__cookie__:", 0) == 0);
    CHECK(text.size() == std::string("__cookie__:").size() + 64);
    // No temporary files are left behind.
    size_t entries = 0;
    for (auto const& entry : std::filesystem::directory_iterator(dir.path)) {
        (void)entry;
        ++entries;
    }
    CHECK(entries == 1);

    kj_env env;
    client c(env, ready.get());
    CHECK(c.login("__cookie__", text.substr(11).c_str()) != nullptr);
    CHECK(c.login("__cookie__", "wrong") == nullptr);
    CHECK(c.last_error == v1::ErrorCode::UNAUTHENTICATED);
}

TEST_CASE("capnp rpc cookie replacement never writes through a symlink", "[capnp rpc][cookie]") {
    temp_dir dir;
    auto const victim = dir.path / "victim";
    { std::ofstream(victim) << "do not touch"; }
    auto const cookie = dir.path / ".cookie";
    std::filesystem::create_symlink(victim, cookie);

    cookie_node node(cookie);
    auto ready = node.listening.get_future();
    REQUIRE(ready.wait_for(10s) == std::future_status::ready);

    CHECK(slurp(victim) == "do not touch");
    CHECK( ! std::filesystem::is_symlink(cookie));
    CHECK(mode_of(cookie) == 0600);
    CHECK(slurp(cookie).rfind("__cookie__:", 0) == 0);
}

TEST_CASE("capnp rpc does not listen when the cookie cannot be written", "[capnp rpc][cookie]") {
    temp_dir dir;
    cookie_node node(dir.path / "missing-directory" / ".cookie");
    REQUIRE(node.finished.wait_for(10s) == std::future_status::ready);
    node.finished.get();
    CHECK(node.listening.get_future().wait_for(0s) != std::future_status::ready);
    CHECK( ! std::filesystem::exists(dir.path / "missing-directory"));
}
#endif

// ---- mining ------------------------------------------------------------------

namespace {

crpc::next_block sample_next_block(bool with_progress) {
    crpc::next_block block{0x20000000, filled(0x21), 801, 0x1d00ffff, filled(0x22), 1000, 1500,
        625000600, 32000000, 226950, std::nullopt};
    if (with_progress) {
        block.progress = node::rpc::chain_progress{4807, 600, 600};
    }
    return block;
}

std::vector<uint8_t> vector_of(capnp::Data::Reader data) {
    return std::vector<uint8_t>(data.begin(), data.end());
}

} // namespace

TEST_CASE("capnp rpc returns typed block templates", "[capnp rpc][capnp mining]") {
    harness node({}, [](fake_reader& reader) {
        reader.full = [] {
            crpc::full_template answer{sample_next_block(true), {}};
            answer.transactions.push_back({data_chunk{1, 2, 3}, filled(0x31), {}, 100, 1});
            answer.transactions.push_back({data_chunk{4, 5}, filled(0x32), {1}, 200, 2});
            return answer;
        };
        reader.light = [] {
            return crpc::light_template{sample_next_block(false), "job-7", {filled(0x41), filled(0x42)}};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();
    {
        auto response = env.wait(chain.getBlockTemplateRequest().send());
        auto result = response.getResult();
        REQUIRE(result.isOk());
        auto next = result.getOk().getNextBlock();
        CHECK(next.getVersion() == 0x20000000u);
        CHECK(vector_of(next.getPreviousBlockHash()) == std::vector<uint8_t>(32, 0x21));
        CHECK(next.getHeight() == 801u);
        CHECK(next.getBits() == 0x1d00ffffu);
        CHECK(vector_of(next.getTarget()) == std::vector<uint8_t>(32, 0x22));
        CHECK(next.getMinTime() == 1000u);
        CHECK(next.getCurrentTime() == 1500u);
        CHECK(next.getCoinbaseValue() == 625000600u);
        CHECK(next.getSizeLimit() == 32000000u);
        CHECK(next.getSigchecksLimit() == 226950u);
        REQUIRE(next.getProgress().isKnown());
        CHECK(next.getProgress().getKnown().getTicks() == 4807u);
        CHECK(next.getProgress().getKnown().getTargetTime() == 600u);
        auto txs = result.getOk().getTransactions();
        REQUIRE(txs.size() == 2u);
        CHECK(vector_of(txs[0].getWire()) == std::vector<uint8_t>{1, 2, 3});
        CHECK(vector_of(txs[0].getHash()) == std::vector<uint8_t>(32, 0x31));
        CHECK(txs[0].getDepends().size() == 0u);
        CHECK(txs[0].getFee() == 100u);
        CHECK(txs[0].getSigchecks() == 1u);
        REQUIRE(txs[1].getDepends().size() == 1u);
        CHECK(txs[1].getDepends()[0] == 1u);
        CHECK(txs[1].getFee() == 200u);
    }
    {
        auto response = env.wait(chain.getBlockTemplateLightRequest().send());
        auto result = response.getResult();
        REQUIRE(result.isOk());
        CHECK(result.getOk().getNextBlock().getProgress().isNone());
        CHECK(result.getOk().getNextBlock().getHeight() == 801u);
        CHECK(std::string(result.getOk().getJobId().cStr()) == "job-7");
        auto branch = result.getOk().getMerkleBranch();
        REQUIRE(branch.size() == 2u);
        CHECK(vector_of(branch[0]) == std::vector<uint8_t>(32, 0x41));
        CHECK(vector_of(branch[1]) == std::vector<uint8_t>(32, 0x42));
    }
}

TEST_CASE("capnp rpc submitBlock and submitBlockLight pass the bytes and the job and answer the verdict", "[capnp rpc][capnp mining]") {
    std::vector<std::pair<data_chunk, std::string>> seen;
    std::mutex seen_mutex;
    std::atomic<crpc::block_verdict> next_verdict{crpc::block_verdict::accepted};
    harness node({}, [&](fake_reader& reader) {
        reader.block_submit = [&](data_chunk const& wire, std::string const& job) {
            std::lock_guard const lock(seen_mutex);
            seen.emplace_back(wire, job);
            auto const verdict = next_verdict.load();
            return crpc::submitted_block{filled(0x55), verdict, "reason-" + std::to_string(int(verdict))};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();
    data_chunk const wire{0xb1, 0x0c, 0x4b};

    std::vector<std::pair<crpc::block_verdict, v1::BlockVerdict>> const verdicts{
        {crpc::block_verdict::accepted, v1::BlockVerdict::ACCEPTED},
        {crpc::block_verdict::duplicate, v1::BlockVerdict::DUPLICATE},
        {crpc::block_verdict::duplicate_invalid, v1::BlockVerdict::DUPLICATE_INVALID},
        {crpc::block_verdict::duplicate_inconclusive, v1::BlockVerdict::DUPLICATE_INCONCLUSIVE},
        {crpc::block_verdict::inconclusive, v1::BlockVerdict::INCONCLUSIVE},
        {crpc::block_verdict::rejected, v1::BlockVerdict::REJECTED},
    };
    for (auto const& [verdict, expected] : verdicts) {
        CAPTURE(int(verdict));
        next_verdict = verdict;
        auto request = chain.submitBlockRequest();
        request.setWire(kj::arrayPtr(wire.data(), wire.size()));
        auto response = env.wait(request.send());
        auto result = response.getResult();
        REQUIRE(result.isOk());
        CHECK(result.getOk().getVerdict() == expected);
        CHECK(std::string(result.getOk().getReason().cStr()) == "reason-" + std::to_string(int(verdict)));
        CHECK(vector_of(result.getOk().getHash()) == std::vector<uint8_t>(32, 0x55));
    }

    next_verdict = crpc::block_verdict::rejected;
    auto request = chain.submitBlockLightRequest();
    request.setWire(kj::arrayPtr(wire.data(), wire.size()));
    request.setJobId("job-9");
    auto response = env.wait(request.send());
    REQUIRE(response.getResult().isOk());
    CHECK(response.getResult().getOk().getVerdict() == v1::BlockVerdict::REJECTED);

    std::lock_guard const lock(seen_mutex);
    REQUIRE(seen.size() == verdicts.size() + 1);
    for (size_t i = 0; i < verdicts.size(); ++i) {
        CHECK(seen[i].first == wire);
        CHECK(seen[i].second.empty());
    }
    CHECK(seen.back().first == wire);
    CHECK(seen.back().second == "job-9");
}

TEST_CASE("capnp rpc takes a block of the largest size a peer may relay", "[capnp rpc][capnp mining]") {
    std::atomic<size_t> received{0};
    harness node({}, [&](fake_reader& reader) {
        reader.block_submit = [&](data_chunk const& wire, std::string const&) {
            received = wire.size();
            return crpc::submitted_block{filled(0x55), crpc::block_verdict::rejected, "rejected"};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    // The largest message a peer may send fits the default request limit.
    data_chunk const largest(max_payload_size, 0x6a);
    auto request = chain.submitBlockRequest();
    request.setWire(kj::arrayPtr(largest.data(), largest.size()));
    auto response = env.wait(request.send());
    CHECK(response.getResult().isOk());
    CHECK(received == max_payload_size);
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc mining errors keep their meaning", "[capnp rpc][capnp mining]") {
    harness node({}, [](fake_reader& reader) {
        reader.full = []() -> crpc::result<crpc::full_template> {
            return std::unexpected(crpc::failure{crpc::status::unavailable, "behind"});
        };
        reader.light = []() -> crpc::result<crpc::light_template> {
            return std::unexpected(crpc::failure{crpc::status::internal, "broken"});
        };
        reader.block_submit = [](data_chunk const&, std::string const& job) -> crpc::result<crpc::submitted_block> {
            if (job.empty()) {
                return std::unexpected(crpc::failure{crpc::status::invalid_argument, "not a block"});
            }
            return std::unexpected(crpc::failure{crpc::status::not_found, "job_id not found or expired"});
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();
    {
        auto response = env.wait(chain.getBlockTemplateRequest().send());
        REQUIRE(response.getResult().isError());
        CHECK(response.getResult().getError().getCode() == v1::ErrorCode::UNAVAILABLE);
    }
    {
        auto response = env.wait(chain.getBlockTemplateLightRequest().send());
        REQUIRE(response.getResult().isError());
        CHECK(response.getResult().getError().getCode() == v1::ErrorCode::INTERNAL);
    }
    {
        auto response = env.wait(chain.submitBlockRequest().send());
        REQUIRE(response.getResult().isError());
        CHECK(response.getResult().getError().getCode() == v1::ErrorCode::INVALID_ARGUMENT);
    }
    {
        auto request = chain.submitBlockLightRequest();
        request.setJobId("gone");
        auto response = env.wait(request.send());
        REQUIRE(response.getResult().isError());
        CHECK(response.getResult().getError().getCode() == v1::ErrorCode::NOT_FOUND);
        CHECK(std::string(response.getResult().getError().getMessage().cStr()) == "job_id not found or expired");
    }
}

TEST_CASE("capnp rpc full template larger than the payload limit is refused", "[capnp rpc][capnp mining]") {
    // Two transactions of five bytes each: ten bytes of payload.
    auto const template_of = [] {
        crpc::full_template answer{sample_next_block(false), {}};
        answer.transactions.push_back({data_chunk(5, 1), filled(0x31), {}, 0, 0});
        answer.transactions.push_back({data_chunk(5, 2), filled(0x32), {}, 0, 0});
        return answer;
    };
    for (size_t const limit : {size_t(10), size_t(9)}) {
        CAPTURE(limit);
        crpc::limits limits;
        limits.max_payload_bytes = limit;
        harness node(limits, [&](fake_reader& reader) { reader.full = template_of; });
        kj_env env;
        client c(env, node.port());
        auto chain = c.chain();
        auto response = env.wait(chain.getBlockTemplateRequest().send());
        if (limit == 10) {
            CHECK(response.getResult().isOk());
        } else {
            REQUIRE(response.getResult().isError());
            CHECK(response.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);
        }
    }
}

namespace {

hash_digest hash_of(capnp::Data::Reader data) {
    hash_digest hash{};
    REQUIRE(data.size() == hash.size());
    std::copy(data.begin(), data.end(), hash.begin());
    return hash;
}

uint32_t solve_nonce(v1::BlockTemplate::Reader tmpl, hash_digest const& coinbase_hash,
    std::vector<hash_digest> const& branch, uint32_t timestamp) {
    auto const prev = hash_of(tmpl.getPreviousBlockHash());
    auto const merkle = node::mining::coinbase_merkle_root(coinbase_hash, branch);
    auto const bits = tmpl.getBits();
    for (uint64_t nonce = 0; nonce <= std::numeric_limits<uint32_t>::max(); ++nonce) {
        domain::chain::header header{tmpl.getVersion(), prev, merkle, timestamp, bits, uint32_t(nonce)};
        if (header.is_valid_proof_of_work(domain::chain::hash(header), /*retarget*/ false)) {
            return uint32_t(nonce);
        }
    }
    throw std::runtime_error("no nonce satisfied regtest target");
}

struct real_mining_node {
    explicit real_mining_node(char const* tag, uint32_t seed_blocks = 0)
        : pool(2)
        , submissions(std::make_shared<blockchain::block_submission_channel>(4, 1))
        , chain(tag, 0)
    {
        REQUIRE(chain.created());
        REQUIRE(chain.start(submissions));
        if (seed_blocks > 0) {
            auto const base_time = uint32_t(zulu_time()) - (seed_blocks + 30) * test::block_spacing;
            auto prev = domain::chain::block::genesis_regtest().hash();
            trunk.reserve(seed_blocks);
            for (uint32_t h = 1; h <= seed_blocks; ++h) {
                trunk.push_back(test::mine_block(prev, h, base_time + h * test::block_spacing, 0, {}, 0));
                prev = trunk.back().hash();
            }
            REQUIRE(chain.organizer().add_headers(test::headers_of(trunk)).headers_added == seed_blocks);
            test::persist_headers(chain, trunk, 1);
            test::connect_bodies(chain, trunk, 1);
        }

        p2p_cfg.identifier = 0xdab5bffa;
        p2p_cfg.protocol_maximum = 70015;
        p2p_cfg.inbound_port = 0;
        p2p_cfg.inbound_connections = 0;
        p2p_cfg.outbound_connections = 0;
        p2p_cfg.threads = 1;
        p2p_cfg.hosts_file = chain.dir() / "hosts.dat";
        p2p_cfg.banlist_file = chain.dir() / "banlist.dat";
        p2p_cfg.peers_file = chain.dir() / "peers.dat";
        network = std::make_unique<node::p2p_node>(p2p_cfg);
        auto net_start = ::asio::co_spawn(pool, network->start(), ::asio::use_future);
        REQUIRE(net_start.get() == error::success);

        sync_done = ::asio::co_spawn(pool,
            node::sync::sync_orchestrator(chain.chain(), chain.organizer(), *network,
                domain::config::network::regtest,
                [](std::string const& reason) { FAIL("sync failed: " << reason); },
                node::sync::node_header_walk_timing, submissions.get()),
            ::asio::use_future);

        reader = std::make_unique<crpc::chain_reader>(chain.chain());
        rpc_cfg.enabled = true;
        rpc_cfg.port = 0;
        rpc_cfg.user = test_user;
        rpc_cfg.password = test_password;
        crpc::server_options options;
        options.work_changes = &changes.subscribe();
        options.on_listening = [this](uint16_t bound) { listening.set_value(bound); };
        server = std::make_unique<crpc::server>(rpc_cfg, *reader, pool.get_executor(), options);

        // Start work_changes after subscribing and before running the server.
        changes_done = ::asio::co_spawn(pool, changes.run(chain.chain()), ::asio::use_future);
        server_done = ::asio::co_spawn(pool, server->run(), ::asio::use_future);

        auto ready = listening.get_future();
        REQUIRE(ready.wait_for(10s) == std::future_status::ready);
        port = ready.get();
    }

    ~real_mining_node() {
        if (server) {
            server->stop();
            if (server_done.valid()) (void)server_done.wait_for(15s);
        }
        changes.stop();
        if (changes_done.valid()) (void)changes_done.wait_for(10s);
        if (network) {
            network->stop();
            if (sync_done.valid()) (void)sync_done.wait_for(15s);
        }
        server.reset();
        reader.reset();
        network.reset();
        pool.join();
    }

    ::asio::thread_pool pool;
    std::shared_ptr<blockchain::block_submission_channel> submissions;
    test::chain_fixture chain;
    std::vector<domain::chain::block> trunk;
    node::mining::work_changes changes;
    kth::network::settings p2p_cfg;
    node::rpc_settings rpc_cfg;
    std::unique_ptr<node::p2p_node> network;
    std::unique_ptr<crpc::chain_reader> reader;
    std::unique_ptr<crpc::server> server;
    std::promise<uint16_t> listening;
    std::future<void> sync_done;
    std::future<void> changes_done;
    std::future<void> server_done;
    uint16_t port{0};
};

} // namespace

TEST_CASE("capnp rpc createNewBlock, getTransactions and submitSolution round-trip fields and limits", "[capnp rpc][capnp mining]") {
    std::atomic<uint64_t> seen_tx_id{0};
    std::atomic<uint64_t> seen_sol_id{0};
    uint32_t seen_version = 0;
    uint32_t seen_timestamp = 0;
    uint32_t seen_nonce = 0;
    data_chunk seen_coinbase;

    crpc::limits limits;
    limits.max_payload_bytes = 10;
    harness node(limits, [&](fake_reader& reader) {
        reader.create_template = [] {
            return crpc::created_template{7, sample_next_block(true), {filled(0x41), filled(0x42)}};
        };
        reader.template_txs = [&](uint64_t id) {
            seen_tx_id = id;
            crpc::template_transactions out;
            out.transactions.push_back({data_chunk(5, 1), filled(0x31), {}, 100, 1});
            out.transactions.push_back({data_chunk(5, 2), filled(0x32), {1}, 200, 2});
            return out;
        };
        reader.submit_sol = [&](uint64_t id, crpc::solution_submission const& sol) {
            seen_sol_id = id;
            seen_version = sol.version;
            seen_timestamp = sol.timestamp;
            seen_nonce = sol.nonce;
            seen_coinbase = sol.coinbase;
            return crpc::submitted_block{filled(0x88), crpc::block_verdict::accepted, ""};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();

    auto created = env.wait(chain.createNewBlockRequest().send());
    REQUIRE(created.getResult().isOk());
    auto ok = created.getResult().getOk();
    CHECK(ok.getNextBlock().getHeight() == 801u);
    REQUIRE(ok.getMerkleBranch().size() == 2u);
    CHECK(vector_of(ok.getMerkleBranch()[0]) == std::vector<uint8_t>(32, 0x41));
    auto tmpl = ok.getTemplate();

    // 10 bytes fits max_payload_bytes = 10.
    auto txs = env.wait(tmpl.getTransactionsRequest().send());
    REQUIRE(txs.getResult().isOk());
    REQUIRE(txs.getResult().getOk().size() == 2u);
    CHECK(seen_tx_id == 7u);
    CHECK(vector_of(txs.getResult().getOk()[0].getWire()) == std::vector<uint8_t>(5, 1));
    CHECK(txs.getResult().getOk()[1].getDepends().size() == 1u);

    auto sol = tmpl.submitSolutionRequest();
    sol.setVersion(0x20000000u);
    sol.setTimestamp(1700u);
    sol.setNonce(99u);
    data_chunk const cb{0xaa, 0xbb, 0xcc};
    sol.setCoinbase(kj::arrayPtr(cb.data(), cb.size()));
    auto sub = env.wait(sol.send());
    REQUIRE(sub.getResult().isOk());
    CHECK(sub.getResult().getOk().getVerdict() == v1::BlockVerdict::ACCEPTED);
    CHECK(seen_sol_id == 7u);
    CHECK(seen_version == 0x20000000u);
    CHECK(seen_timestamp == 1700u);
    CHECK(seen_nonce == 99u);
    CHECK(seen_coinbase == cb);

    // 11 bytes exceeds max_payload_bytes = 10.
    crpc::limits tight;
    tight.max_payload_bytes = 9;
    harness small(tight, [](fake_reader& reader) {
        reader.create_template = [] {
            return crpc::created_template{1, sample_next_block(false), {}};
        };
        reader.template_txs = [](uint64_t) {
            crpc::template_transactions out;
            out.transactions.push_back({data_chunk(5, 1), filled(0x31), {}, 0, 0});
            out.transactions.push_back({data_chunk(5, 2), filled(0x32), {}, 0, 0});
            return out;
        };
    });
    client c2(env, small.port());
    auto tmpl2 = env.wait(c2.chain().createNewBlockRequest().send()).getResult().getOk().getTemplate();
    auto refused = env.wait(tmpl2.getTransactionsRequest().send());
    REQUIRE(refused.getResult().isError());
    CHECK(refused.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);
}

TEST_CASE("capnp rpc waitNext uses its own waiter pool and handles next, timedOut, cancel and stop", "[capnp rpc][capnp mining]") {
    crpc::limits limits;
    limits.max_in_flight = 1;
    limits.max_in_flight_per_connection = 1;
    limits.max_waiters = 1;
    limits.max_waiters_per_connection = 1;

    std::atomic<int> wait_running{0};
    std::atomic<int> wait_cancelled{0};
    std::atomic<bool> block_wait{true};
    harness node(limits, [&](fake_reader& reader) {
        reader.create_template = [] {
            return crpc::created_template{1, sample_next_block(false), {}};
        };
        reader.wait_next = [&](uint64_t, crpc::wait_next_options const& opts,
                node::mining::work_bell*) -> ::asio::awaitable<crpc::result<crpc::wait_next_outcome>> {
            if (block_wait.load()) {
                ++wait_running;
                reader.changed();
                struct leave {
                    std::atomic<int>& running;
                    fake_reader& reader;
                    ~leave() { --running; reader.changed(); }
                } guard{wait_running, reader};
                try {
                    co_await reader.gate.async_receive(::asio::use_awaitable);
                } catch (std::system_error const&) {
                    ++wait_cancelled;
                    reader.changed();
                    throw;
                }
            }
            if (opts.timeout_ms == 1) {
                co_return crpc::wait_next_outcome{std::nullopt};
            }
            auto next = sample_next_block(true);
            next.height = 802u;
            co_return crpc::wait_next_outcome{crpc::created_template{2, next, {filled(0x99)}}};
        };
    });
    kj_env env;
    client c(env, node.port());
    auto chain = c.chain();
    auto tmpl = env.wait(chain.createNewBlockRequest().send()).getResult().getOk().getTemplate();

    {
        auto req = tmpl.waitNextRequest();
        req.getOptions().setTimeoutMs(5000);
        auto parked = req.send();
        REQUIRE(eventually(env, node.reader, [&] { return wait_running == 1; }));

        // Second waitNext hits max_waiters, while regular calls (getChainInfo & submitSolution) proceed.
        auto busy_wait = env.wait(tmpl.waitNextRequest().send());
        REQUIRE(busy_wait.getResult().isError());
        CHECK(busy_wait.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);

        CHECK(env.wait(chain.getChainInfoRequest().send()).getResult().isOk());
        CHECK(env.wait(tmpl.submitSolutionRequest().send()).getResult().isOk());
    }   // dropped promise cancels owner-strand wait and frees waiter slot

    REQUIRE(eventually(env, node.reader, [&] { return wait_cancelled == 1 && wait_running == 0; }));

    // Cancel unwinds fake_reader::wait_next before run_operation's completion
    // handler runs shared.release_waiter() on the owner strand, so flush the
    // owner strand via a lightweight read and retry if still draining.
    (void)env.wait(chain.getChainInfoRequest().send());
    block_wait = false;
    {
        bool timed_out = false;
        for (int attempt = 0; attempt < 200; ++attempt) {
            auto req = tmpl.waitNextRequest();
            req.getOptions().setTimeoutMs(1);
            auto resp = env.wait(req.send());
            if (resp.getResult().isError() &&
                resp.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED) {
                env.sleep(5ms);
                continue;
            }
            timed_out = resp.getResult().isTimedOut();
            break;
        }
        CHECK(timed_out);
    }
    {
        bool got_next = false;
        for (int attempt = 0; attempt < 200; ++attempt) {
            auto req = tmpl.waitNextRequest();
            req.getOptions().setTimeoutMs(500);
            auto resp = env.wait(req.send());
            if (resp.getResult().isError() &&
                resp.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED) {
                env.sleep(5ms);
                continue;
            }
            REQUIRE(resp.getResult().isNext());
            CHECK(resp.getResult().getNext().getNextBlock().getHeight() == 802u);
            REQUIRE(resp.getResult().getNext().getMerkleBranch().size() == 1u);
            got_next = true;
            break;
        }
        REQUIRE(got_next);
    }

    // Blocking again then calling stop() unwinds the parked waitNext promptly.
    (void)env.wait(chain.getChainInfoRequest().send());
    block_wait = true;
    auto parked = tmpl.waitNextRequest().send();
    REQUIRE(eventually(env, node.reader, [&] { return wait_running == 1; }));
    REQUIRE(node.stop_and_join());
    CHECK(wait_running == 0);
}

TEST_CASE("capnp rpc bounds held MiningTemplate capabilities and releases them on drop and disconnect", "[capnp rpc][capnp mining]") {
    crpc::limits limits;
    limits.max_templates = 3;
    limits.max_templates_per_connection = 2;

    std::atomic<uint64_t> next_id{1};
    harness node(limits, [&](fake_reader& reader) {
        reader.create_template = [&] {
            return crpc::created_template{next_id.fetch_add(1), sample_next_block(false), {}};
        };
    });
    kj_env env;
    client a(env, node.port());
    auto chain_a = a.chain();

    auto t1 = env.wait(chain_a.createNewBlockRequest().send()).getResult().getOk().getTemplate();
    auto t2 = env.wait(chain_a.createNewBlockRequest().send()).getResult().getOk().getTemplate();
    // Third on the same connection hits max_templates_per_connection.
    auto refused_a = env.wait(chain_a.createNewBlockRequest().send());
    REQUIRE(refused_a.getResult().isError());
    CHECK(refused_a.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);

    {
        client b(env, node.port());
        auto chain_b = b.chain();
        auto t3 = env.wait(chain_b.createNewBlockRequest().send()).getResult().getOk().getTemplate();
        // Global max_templates = 3 is now full even for connection B.
        auto refused_b = env.wait(chain_b.createNewBlockRequest().send());
        REQUIRE(refused_b.getResult().isError());
        CHECK(refused_b.getResult().getError().getCode() == v1::ErrorCode::RESOURCE_EXHAUSTED);
    }   // connection B closed: t3 is released
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.released_count >= 1u; }));

    // Drop t1 on connection A: releases its slot so A can allocate again.
    t1 = nullptr;
    (void)env.wait(chain_a.getChainInfoRequest().send());
    REQUIRE(eventually(env, node.reader, [&] { return node.reader.released_count >= 2u; }));

    auto t4 = env.wait(chain_a.createNewBlockRequest().send());
    CHECK(t4.getResult().isOk());
    CHECK(node.stop_and_join());
}

TEST_CASE("capnp rpc createNewBlock and submitSolution mine onto a real chain", "[capnp rpc][capnp mining]") {
    real_mining_node node("capnp_real_mining", /*seed_blocks*/ 1);
    kj_env env;
    client c(env, node.port);
    auto chain = c.chain();

    auto created = env.wait(chain.createNewBlockRequest().send());
    REQUIRE(created.getResult().isOk());
    auto ok = created.getResult().getOk();
    auto next = ok.getNextBlock();
    REQUIRE(next.getHeight() == 2u);
    REQUIRE(hash_of(next.getPreviousBlockHash()) == node.trunk.back().hash());
    CHECK(ok.getMerkleBranch().size() == 0u);

    auto tmpl = ok.getTemplate();
    auto txs = env.wait(tmpl.getTransactionsRequest().send());
    REQUIRE(txs.getResult().isOk());
    CHECK(txs.getResult().getOk().size() == 0u);

    auto submit_sol = [&](uint32_t version, uint32_t ts, uint32_t nonce, data_chunk const& cb) {
        auto req = tmpl.submitSolutionRequest();
        req.setVersion(version);
        req.setTimestamp(ts);
        req.setNonce(nonce);
        req.setCoinbase(kj::arrayPtr(cb.data(), cb.size()));
        return env.wait(req.send());
    };

    // Malformed / non-coinbase bytes return invalidArgument.
    {
        auto resp = submit_sol(next.getVersion(), next.getCurrentTime(), 0, data_chunk{0x01, 0x02});
        REQUIRE(resp.getResult().isError());
        CHECK(resp.getResult().getError().getCode() == v1::ErrorCode::INVALID_ARGUMENT);
    }

    auto const cb = test::coinbase_tx(2, 11, next.getCoinbaseValue());
    auto const cb_wire = to_data_chunk(cb, /*wire*/ true);

    // Nonce whose header hash misses the target is rejected as high-hash.
    uint32_t const good_nonce = solve_nonce(next, cb.hash(), {}, next.getCurrentTime());
    uint32_t bad_nonce = good_nonce + 1;
    auto const prev_hash = hash_of(next.getPreviousBlockHash());
    auto const merkle = node::mining::coinbase_merkle_root(cb.hash(), {});
    for (;; ++bad_nonce) {
        domain::chain::header h{next.getVersion(), prev_hash, merkle, next.getCurrentTime(),
            next.getBits(), bad_nonce};
        if ( ! h.is_valid_proof_of_work(domain::chain::hash(h), false)) {
            break;
        }
    }
    {
        auto resp = submit_sol(next.getVersion(), next.getCurrentTime(), bad_nonce, cb_wire);
        REQUIRE(resp.getResult().isOk());
        CHECK(resp.getResult().getOk().getVerdict() == v1::BlockVerdict::REJECTED);
        CHECK(std::string(resp.getResult().getOk().getReason().cStr()) == "high-hash");
    }

    // Overclaiming coinbase with valid PoW is rejected as bad-cb-amount.
    {
        auto const greedy = test::coinbase_tx(2, 12, next.getCoinbaseValue() + 1);
        uint32_t const greedy_nonce = solve_nonce(next, greedy.hash(), {}, next.getCurrentTime());
        auto resp = submit_sol(next.getVersion(), next.getCurrentTime(), greedy_nonce,
            to_data_chunk(greedy, /*wire*/ true));
        REQUIRE(resp.getResult().isOk());
        CHECK(resp.getResult().getOk().getVerdict() == v1::BlockVerdict::REJECTED);
        CHECK(std::string(resp.getResult().getOk().getReason().cStr()) == "bad-cb-amount");
    }

    // Valid solution is accepted and advances the tip; re-submitting it is duplicate.
    auto accepted = submit_sol(next.getVersion(), next.getCurrentTime(), good_nonce, cb_wire);
    REQUIRE(accepted.getResult().isOk());
    CHECK(accepted.getResult().getOk().getVerdict() == v1::BlockVerdict::ACCEPTED);
    auto const mined_hash = hash_of(accepted.getResult().getOk().getHash());
    REQUIRE(node.chain.chain().chain_view()->tip_hash == mined_hash);
    REQUIRE(node.chain.chain().chain_view()->connected_tip_height == 2u);

    auto duplicate = submit_sol(next.getVersion(), next.getCurrentTime(), good_nonce, cb_wire);
    REQUIRE(duplicate.getResult().isOk());
    CHECK(duplicate.getResult().getOk().getVerdict() == v1::BlockVerdict::DUPLICATE);
}

TEST_CASE("capnp rpc waitNext wakes on tip and obeys +/-1 satoshi mempool feeThreshold on a real chain", "[capnp rpc][capnp mining]") {
    real_mining_node node("capnp_real_wait_next", /*seed_blocks*/ 100);
    kj_env env;
    client c(env, node.port);
    auto chain = c.chain();

    auto created = env.wait(chain.createNewBlockRequest().send());
    REQUIRE(created.getResult().isOk());
    auto nb0 = created.getResult().getOk().getNextBlock();
    REQUIRE(nb0.getHeight() == 101u);
    auto t0 = created.getResult().getOk().getTemplate();

    // No changes within timeout -> timedOut.
    {
        auto req = t0.waitNextRequest();
        req.getOptions().setTimeoutMs(60);
        req.getOptions().setMinMempoolWaitMs(0);
        req.getOptions().setFeeThreshold(0);
        auto resp = env.wait(req.send());
        CHECK(resp.getResult().isTimedOut());
    }

    // New tip wakes waitNext immediately even with minMempoolWaitMs = 60s and max feeThreshold.
    v1::MiningTemplate::Client t1 = t0;
    {
        auto wait_req = t0.waitNextRequest();
        wait_req.getOptions().setTimeoutMs(10000);
        wait_req.getOptions().setMinMempoolWaitMs(60000);
        wait_req.getOptions().setFeeThreshold(std::numeric_limits<uint64_t>::max());
        auto parked_wait = wait_req.send();

        auto const cb = test::coinbase_tx(101, 21, nb0.getCoinbaseValue());
        uint32_t const nonce = solve_nonce(nb0, cb.hash(), {}, nb0.getCurrentTime());
        auto sub_req = t0.submitSolutionRequest();
        sub_req.setVersion(nb0.getVersion());
        sub_req.setTimestamp(nb0.getCurrentTime());
        sub_req.setNonce(nonce);
        auto const cb_wire = to_data_chunk(cb, /*wire*/ true);
        sub_req.setCoinbase(kj::arrayPtr(cb_wire.data(), cb_wire.size()));
        auto sub_resp = env.wait(sub_req.send());
        REQUIRE(sub_resp.getResult().isOk());
        REQUIRE(sub_resp.getResult().getOk().getVerdict() == v1::BlockVerdict::ACCEPTED);
        auto const block101_hash = hash_of(sub_resp.getResult().getOk().getHash());

        auto wait_resp = env.wait(kj::mv(parked_wait));
        REQUIRE(wait_resp.getResult().isNext());
        auto next1 = wait_resp.getResult().getNext();
        CHECK(next1.getNextBlock().getHeight() == 102u);
        CHECK(hash_of(next1.getNextBlock().getPreviousBlockHash()) == block101_hash);
        t1 = next1.getTemplate();
    }

    // Admit a mempool transaction paying exact fee F = 1500 satoshis, and pin
    // +/-1 satoshi around F on feeThreshold.
    constexpr uint64_t exact_fee = 1500;
    auto const flags = node.chain.chain().chain_settings().enabled_flags();
    auto const& matured_cb = node.trunk.front().transactions().front();
    auto const spend = test::spend_p2pkh(matured_cb, 0, matured_cb.outputs()[0].value() - exact_fee, flags);
    auto const spend_wire = to_data_chunk(spend, /*wire*/ true);
    REQUIRE(env.wait(submit_request(chain, spend_wire).send()).getResult().isOk());
    REQUIRE(node.chain.chain().mempool_ref().contains(spend.hash()));

    // F + 1 does not wake.
    {
        auto req = t1.waitNextRequest();
        req.getOptions().setTimeoutMs(100);
        req.getOptions().setMinMempoolWaitMs(0);
        req.getOptions().setFeeThreshold(exact_fee + 1);
        CHECK(env.wait(req.send()).getResult().isTimedOut());
    }

    // UINT64_MAX ignores mempool changes (tip-only).
    {
        auto req = t1.waitNextRequest();
        req.getOptions().setTimeoutMs(100);
        req.getOptions().setMinMempoolWaitMs(0);
        req.getOptions().setFeeThreshold(std::numeric_limits<uint64_t>::max());
        CHECK(env.wait(req.send()).getResult().isTimedOut());
    }

    // Exact feeThreshold = F wakes and delivers the template containing `spend`.
    auto req_ok = t1.waitNextRequest();
    req_ok.getOptions().setTimeoutMs(5000);
    req_ok.getOptions().setMinMempoolWaitMs(0);
    req_ok.getOptions().setFeeThreshold(exact_fee);
    auto wake_resp = env.wait(req_ok.send());
    REQUIRE(wake_resp.getResult().isNext());
    auto next2 = wake_resp.getResult().getNext();
    auto nb2 = next2.getNextBlock();
    CHECK(nb2.getHeight() == 102u);
    CHECK(nb2.getCoinbaseValue() == domain::chain::block::subsidy(102u, false) + exact_fee);
    REQUIRE(next2.getMerkleBranch().size() == 1u);
    std::vector<hash_digest> branch2{hash_of(next2.getMerkleBranch()[0])};

    auto t2 = next2.getTemplate();
    auto txs2 = env.wait(t2.getTransactionsRequest().send());
    REQUIRE(txs2.getResult().isOk());
    REQUIRE(txs2.getResult().getOk().size() == 1u);
    CHECK(hash_of(txs2.getResult().getOk()[0].getHash()) == spend.hash());
    CHECK(txs2.getResult().getOk()[0].getFee() == exact_fee);

    // Solve and submit t2 through MiningTemplate.submitSolution; confirm `spend`.
    auto const cb2 = test::coinbase_tx(102, 22, nb2.getCoinbaseValue());
    uint32_t const nonce2 = solve_nonce(nb2, cb2.hash(), branch2, nb2.getCurrentTime());
    auto sub2_req = t2.submitSolutionRequest();
    sub2_req.setVersion(nb2.getVersion());
    sub2_req.setTimestamp(nb2.getCurrentTime());
    sub2_req.setNonce(nonce2);
    auto const cb2_wire = to_data_chunk(cb2, /*wire*/ true);
    sub2_req.setCoinbase(kj::arrayPtr(cb2_wire.data(), cb2_wire.size()));
    auto sub2_resp = env.wait(sub2_req.send());
    REQUIRE(sub2_resp.getResult().isOk());
    CHECK(sub2_resp.getResult().getOk().getVerdict() == v1::BlockVerdict::ACCEPTED);
    CHECK( ! node.chain.chain().mempool_ref().contains(spend.hash()));
}

TEST_CASE("capnp rpc waitNext keeps the mempool floor and waits through a block connection on a real chain", "[capnp rpc][capnp mining]") {
    real_mining_node node("capnp_real_wait_transition", /*seed_blocks*/ 100);
    kj_env env;
    client c(env, node.port);
    auto chain = c.chain();

    auto created = env.wait(chain.createNewBlockRequest().send());
    REQUIRE(created.getResult().isOk());
    REQUIRE(created.getResult().getOk().getNextBlock().getHeight() == 101u);
    auto t0 = created.getResult().getOk().getTemplate();

    // A mempool change after t0 was built.
    constexpr uint64_t exact_fee = 1500;
    auto const flags = node.chain.chain().chain_settings().enabled_flags();
    auto const& matured_cb = node.trunk.front().transactions().front();
    auto const spend = test::spend_p2pkh(matured_cb, 0, matured_cb.outputs()[0].value() - exact_fee, flags);
    auto const spend_wire = to_data_chunk(spend, /*wire*/ true);
    REQUIRE(env.wait(submit_request(chain, spend_wire).send()).getResult().isOk());
    REQUIRE(node.chain.chain().mempool_ref().contains(spend.hash()));

    // Inside minMempoolWaitMs the change is not offered yet.
    {
        auto req = t0.waitNextRequest();
        req.getOptions().setTimeoutMs(100);
        req.getOptions().setMinMempoolWaitMs(10000);
        req.getOptions().setFeeThreshold(0);
        CHECK(env.wait(req.send()).getResult().isTimedOut());
    }

    // While a block is being connected no template can be built. The call
    // waits for the ring that ends the connection instead of failing.
    REQUIRE(node.chain.chain().begin_transition());
    auto parked_req = t0.waitNextRequest();
    parked_req.getOptions().setTimeoutMs(10000);
    parked_req.getOptions().setMinMempoolWaitMs(0);
    parked_req.getOptions().setFeeThreshold(0);
    auto parked = parked_req.send();
    {
        auto req = t0.waitNextRequest();
        req.getOptions().setTimeoutMs(100);
        req.getOptions().setMinMempoolWaitMs(0);
        req.getOptions().setFeeThreshold(0);
        auto resp = env.wait(req.send());
        CHECK(resp.getResult().isTimedOut());
    }
    node.chain.chain().end_transition();

    auto woken = env.wait(kj::mv(parked));
    REQUIRE(woken.getResult().isNext());
    auto next = woken.getResult().getNext();
    CHECK(next.getNextBlock().getHeight() == 101u);
    CHECK(next.getNextBlock().getCoinbaseValue() == domain::chain::block::subsidy(101u, false) + exact_fee);
    auto txs = env.wait(next.getTemplate().getTransactionsRequest().send());
    REQUIRE(txs.getResult().isOk());
    REQUIRE(txs.getResult().getOk().size() == 1u);
    CHECK(hash_of(txs.getResult().getOk()[0].getHash()) == spend.hash());
}
