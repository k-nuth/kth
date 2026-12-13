// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The typed API over the chain bridge, end to end through a real generated
// client and the real transport. The chain behind it is a fake with the
// block_chain query signatures: the adapter logic under test is the same code
// that production instantiates for blockchain::block_chain.

#include <test_helpers.hpp>

#include <atomic>
#include <future>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include <asio/post.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_future.hpp>

#include <kth/domain/chain/compact.hpp>
#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/node/grpc_rpc/chain_handlers.hpp>
#include <kth/node/mining/block_submit.hpp>

#include "grpc_test_support.hpp"

using namespace kth;
using namespace kth::node;
using namespace kth::node::grpc_rpc;
using kth::node::test::client;
namespace v1 = ::kth::rpc::v1;

namespace {

// What block_chain exposes to the adapter, with scripted answers. Every method
// records the thread it ran on, to prove where chain work happens.
struct fake_chain {
    using block_ptr = std::shared_ptr<domain::message::block const>;
    using tx_ptr = std::shared_ptr<domain::message::transaction const>;

    std::mutex mutex;
    std::vector<std::thread::id> threads;
    std::vector<hash_digest> requested;

    // The published chain view: the connected tip's height and hash, together.
    // None before the chain publishes one.
    struct view {
        hash_digest tip_hash;
        size_t connected_tip_height;
    };
    std::function<std::shared_ptr<view const>()> published = [] {
        return std::make_shared<view const>(view{null_hash, 790});
    };
    // The header index: its active tip's height, and the active chain by height.
    int32_t header_height{800};
    std::function<std::expected<hash_digest, int>(size_t)> block_hash;
    // The block lookup is height -> raw body, as the production adapter does it.
    std::function<std::expected<size_t, kth::code>(hash_digest const&)> height_of;
    std::function<std::expected<std::vector<data_chunk>, database::result_code>(uint32_t, uint32_t)> raw;
    ::asio::thread_pool disk_pool{1};   // stands in for the chain's priority pool
    std::vector<std::thread::id> disk_threads;
    std::function<std::expected<std::tuple<tx_ptr, size_t, size_t>, kth::code>(hash_digest const&)> confirmed;
    std::function<std::expected<tx_ptr, kth::code>(hash_digest const&)> pooled;

    void note(hash_digest const* hash = nullptr) {
        std::lock_guard<std::mutex> const lock(mutex);
        threads.push_back(std::this_thread::get_id());
        if (hash) requested.push_back(*hash);
    }

    std::shared_ptr<view const> chain_view() { note(); return published(); }

    struct header_view {
        fake_chain& chain;
        using index_t = uint32_t;
        static constexpr index_t null_index = std::numeric_limits<index_t>::max();
        int32_t active_tip_height() const { chain.note(); return chain.header_height; }
        index_t active_at(int32_t height) const {
            return chain.block_hash(size_t(height)) ? index_t(height) : null_index;
        }
        hash_digest get_hash(index_t index) const { return *chain.block_hash(index); }
    };
    header_view headers() { return {*this}; }

    ::asio::awaitable<std::expected<size_t, kth::code>>
    fetch_block_height(hash_digest const& hash) { note(&hash); co_return height_of(hash); }

    std::expected<std::vector<data_chunk>, database::result_code>
    fetch_blocks_raw(uint32_t from, uint32_t to) {
        {
            std::lock_guard<std::mutex> const lock(mutex);
            disk_threads.push_back(std::this_thread::get_id());
        }
        // Not under the lock: a control's `raw` can wait, and other calls must
        // still record themselves meanwhile.
        return raw(from, to);
    }

    struct pool_view {
        ::asio::thread_pool& pool;
        auto get_executor() { return pool.get_executor(); }
    };
    pool_view thread_pool() { return {disk_pool}; }

    ::asio::awaitable<std::expected<std::tuple<tx_ptr, size_t, size_t>, kth::code>>
    fetch_transaction(hash_digest const& hash, bool) { note(&hash); co_return confirmed(hash); }

    ::asio::awaitable<std::expected<tx_ptr, kth::code>>
    fetch_unconfirmed_transaction(hash_digest const& hash) { note(&hash); co_return pooled(hash); }
};

std::string as_bytes(hash_digest const& hash) {
    return std::string(reinterpret_cast<char const*>(hash.data()), hash.size());
}

std::string as_bytes(data_chunk const& data) {
    return std::string(reinterpret_cast<char const*>(data.data()), data.size());
}

struct harness {
    explicit harness(v1::Network network = v1::NETWORK_MAINNET, transport_options options = {},
                     size_t max_block_reads = default_max_block_reads, bool with_submit = true,
                     bool with_mining = true, bool with_work_stream = true)
        : chain_pool(1)
    {
        // The pool's single thread is the "chain thread": learn its id by running on it.
        std::promise<std::thread::id> id;
        ::asio::post(chain_pool, [&id] { id.set_value(std::this_thread::get_id()); });
        chain_thread = id.get_future().get();

        chain.block_hash = [](size_t) { return std::expected<hash_digest, int>(null_hash); };
        chain.height_of = [](hash_digest const&) { return std::unexpected(kth::code(error::not_found)); };
        chain.raw = [](uint32_t, uint32_t) { return std::unexpected(database::result_code::key_not_found); };
        chain.confirmed = [](hash_digest const&) { return std::unexpected(kth::code(error::not_found)); };
        chain.pooled = [](hash_digest const&) { return std::unexpected(kth::code(error::not_found)); };

        options.port = 0;
        options.user = "user";
        options.password = "secret";
        options.shutdown_grace = std::chrono::milliseconds(200);
        // The adapter of a chain's queries has no submission of its own: the
        // scripted one stands in for the node's, and records where it ran.
        auto reader = make_chain_reader(chain);
        if (with_submit) {
            reader.submit = [this](grpc_rpc::transaction_ptr tx) -> ::asio::awaitable<result<hash_digest>> {
                chain.note();
                co_return submit(std::move(tx));
            };
        }
        // Mining is scripted the same way: what the shared mining work would
        // answer, recorded where it ran.
        if (with_mining) {
            reader.block_template = [this]() -> ::asio::awaitable<result<node::rpc::block_work>> {
                chain.note();
                co_return work();
            };
            reader.light_template = [this]() -> ::asio::awaitable<result<node::rpc::light_block_work>> {
                chain.note();
                auto current = work();
                if ( ! current) {
                    co_return std::unexpected(current.error());
                }
                co_return node::rpc::light_block_work{std::move(*current), job_id};
            };
            reader.submit_block = [this](block_const_ptr block) -> ::asio::awaitable<result<node::rpc::block_outcome>> {
                chain.note();
                {
                    std::lock_guard<std::mutex> const lock(chain.mutex);
                    submitted.push_back(block);
                }
                co_return judge(*block);
            };
            reader.submit_light = [this](std::shared_ptr<domain::message::block const> solved, std::string job)
                    -> ::asio::awaitable<result<node::rpc::block_outcome>> {
                chain.note();
                {
                    std::lock_guard<std::mutex> const lock(chain.mutex);
                    submitted.push_back(solved);
                    jobs_asked.push_back(job);
                }
                co_return judge(*solved);
            };
        }
        if (with_mining && with_work_stream) {
            reader.work_changes = &work_changes;
            reader.work_snapshot = [this] {
                chain.note();
                auto snapshot = work_snap();
                ++snapshot_reads;
                snapshot_reads.notify_all();
                return snapshot;
            };
        }
        service = std::make_unique<transport>(options,
            make_chain_handlers(std::move(reader), network, chain_pool.get_executor(),
                max_block_reads));
        auto const started = service->start();
        REQUIRE(started.has_value());
        port = *started;
    }

    ~harness() {
        service->stop();
        service->join();
        chain_pool.join();
        chain.disk_pool.join();
    }

    fake_chain chain;
    std::function<result<hash_digest>(grpc_rpc::transaction_ptr)> submit = [](grpc_rpc::transaction_ptr tx) {
        return result<hash_digest>(tx->hash());
    };
    std::function<result<node::rpc::block_work>()> work = [] {
        return result<node::rpc::block_work>(std::unexpected(rpc_status{status_code::unavailable, "no work"}));
    };
    std::string job_id = "job";
    std::function<result<node::rpc::block_outcome>(domain::message::block const&)> judge =
        [](domain::message::block const&) {
            return result<node::rpc::block_outcome>(node::rpc::block_outcome{node::rpc::block_verdict::accepted, ""});
        };
    std::atomic<uint64_t> mempool_gen{1};
    node::mining::doorbell work_changes{1};
    using snapshot_result = std::expected<node::rpc::work_snapshot, node::rpc::mining_failure>;
    std::function<snapshot_result()> work_snap = [this]() -> snapshot_result {
        auto const view = chain.chain_view();
        if ( ! view) {
            return std::unexpected(node::rpc::mining_failure{node::rpc::mining_error::unavailable, "no tip"});
        }
        return node::rpc::work_snapshot{view->tip_hash, view->connected_tip_height, mempool_gen.load()};
    };
    // Snapshot reads made so far, by every stream: a test waits for a stream
    // to have read the state before changing it.
    std::atomic<int> snapshot_reads{0};
    void await_snapshot_reads(int count) {
        for (auto seen = snapshot_reads.load(); seen < count; seen = snapshot_reads.load()) {
            snapshot_reads.wait(seen);
        }
    }
    std::vector<std::shared_ptr<domain::message::block const>> submitted;
    std::vector<std::string> jobs_asked;
    ::asio::thread_pool chain_pool;
    std::thread::id chain_thread;
    std::unique_ptr<transport> service;
    uint16_t port{0};
};

} // namespace

TEST_CASE("grpc hash order on the wire is the reverse of the displayed hex", "[grpc chain]") {
    auto const genesis = domain::chain::block::genesis_mainnet();
    auto const display = encode_hash(genesis.hash());
    REQUIRE(display == "000000000019d6689c085ae165831e934ff763ae46a2a6c172b3f1b60a8ce26f");

    // The 32 bytes documented in node.proto for the mainnet genesis block.
    auto const wire = decode_base16("6fe28c0ab6f1b372c1a6a246ae63f74f931e8365e15a089c68d6190000000000");
    REQUIRE(wire.has_value());
    CHECK(as_bytes(genesis.hash()) == as_bytes(*wire));
}

TEST_CASE("grpc GetChainInfo reports network heights and best hash from the chain thread", "[grpc chain]") {
    harness h(v1::NETWORK_CHIPNET);
    auto const tip = domain::chain::block::genesis_mainnet().hash();
    h.chain.published = [tip] { return std::make_shared<fake_chain::view const>(fake_chain::view{tip, 790}); };
    h.chain.header_height = 801;

    auto const info = client(h.port).chain_info();
    REQUIRE(info.status.ok());
    CHECK(info.response.network() == v1::NETWORK_CHIPNET);
    CHECK(info.response.block_height() == 790);
    CHECK(info.response.header_height() == 801);
    CHECK(info.response.best_block_hash() == as_bytes(tip));

    REQUIRE_FALSE(h.chain.threads.empty());
    for (auto const& id : h.chain.threads) {
        CHECK(id == h.chain_thread);   // chain state was never touched from a gRPC thread
    }
}

TEST_CASE("grpc GetChainInfo reports one publication, never a hash beside another height", "[grpc chain]") {
    harness h;
    auto const first = domain::chain::block::genesis_mainnet().hash();
    auto const second = domain::chain::block::genesis_regtest().hash();
    // Each read is another publication: the tip moves between any two of them.
    auto reads = std::make_shared<int>(0);
    h.chain.published = [reads, first, second] {
        auto const n = (*reads)++;
        return std::make_shared<fake_chain::view const>(
            n % 2 == 0 ? fake_chain::view{first, 10} : fake_chain::view{second, 11});
    };
    // Header heights behind the connected tip (as during a reorganization) are
    // reported as the connected one.
    h.chain.header_height = 5;
    auto const info = client(h.port).chain_info();
    REQUIRE(info.status.ok());
    CHECK(*reads == 1);
    CHECK(info.response.block_height() == 10);
    CHECK(info.response.best_block_hash() == as_bytes(first));
    CHECK(info.response.header_height() == 10);
}

TEST_CASE("grpc GetChainInfo is unavailable before the chain publishes a tip", "[grpc chain]") {
    harness h;
    h.chain.published = [] { return std::shared_ptr<fake_chain::view const>{}; };
    CHECK(client(h.port).chain_info().status.error_code() == grpc::StatusCode::UNAVAILABLE);
}

TEST_CASE("grpc GetBlock returns the stored body for the exact bytes asked", "[grpc chain]") {
    harness h;
    auto const genesis = domain::chain::block::genesis_mainnet();
    auto const body = to_data_chunk(static_cast<domain::chain::block const&>(genesis));
    REQUIRE(body.size() == 285);   // 80 byte header + one coinbase transaction
    auto const hash = genesis.hash();
    h.chain.height_of = [&](hash_digest const& asked) {
        return asked == hash ? std::expected<size_t, kth::code>(0)
                             : std::unexpected(kth::code(error::not_found));
    };
    h.chain.block_hash = [&](size_t) { return std::expected<hash_digest, int>(hash); };
    h.chain.raw = [&](uint32_t from, uint32_t to) {
        REQUIRE(from == to);
        return std::expected<std::vector<data_chunk>, database::result_code>(std::vector<data_chunk>{body});
    };

    auto const reply = client(h.port).block(as_bytes(hash));
    REQUIRE(reply.status.ok());
    CHECK(reply.response.height() == 0);
    CHECK(reply.response.raw_block() == as_bytes(body));

    // The hash reached the chain unchanged and unreversed; the disk read ran
    // neither on the chain executor nor on a transport thread.
    REQUIRE(h.chain.requested.size() == 1);
    CHECK(h.chain.requested[0] == hash);
    REQUIRE(h.chain.disk_threads.size() == 1);
    CHECK(h.chain.disk_threads[0] != h.chain_thread);
    CHECK(h.chain.disk_threads[0] != std::this_thread::get_id());

    CHECK(client(h.port).block(as_bytes(null_hash)).status.error_code() == grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("grpc GetBlock rejects a body that is not the block asked for and a reorg during the read", "[grpc chain]") {
    harness h;
    auto const genesis = domain::chain::block::genesis_mainnet();
    auto const other = domain::chain::block::genesis_regtest();
    auto const hash = genesis.hash();
    h.chain.height_of = [&](hash_digest const&) { return std::expected<size_t, kth::code>(5); };
    h.chain.block_hash = [&](size_t) { return std::expected<hash_digest, int>(hash); };

    SECTION("the active body at that height belongs to another block") {
        auto const body = to_data_chunk(static_cast<domain::chain::block const&>(other));
        h.chain.raw = [&](uint32_t, uint32_t) {
            return std::expected<std::vector<data_chunk>, database::result_code>(std::vector<data_chunk>{body});
        };
        CHECK(client(h.port).block(as_bytes(hash)).status.error_code() == grpc::StatusCode::NOT_FOUND);
    }
    SECTION("the active chain no longer holds the block after the read") {
        auto const body = to_data_chunk(static_cast<domain::chain::block const&>(genesis));
        h.chain.raw = [&](uint32_t, uint32_t) {
            return std::expected<std::vector<data_chunk>, database::result_code>(std::vector<data_chunk>{body});
        };
        h.chain.block_hash = [&](size_t) { return std::expected<hash_digest, int>(other.hash()); };
        CHECK(client(h.port).block(as_bytes(hash)).status.error_code() == grpc::StatusCode::ABORTED);
    }
    SECTION("missing body") {
        h.chain.raw = [](uint32_t, uint32_t) { return std::unexpected(database::result_code::key_not_found); };
        CHECK(client(h.port).block(as_bytes(hash)).status.error_code() == grpc::StatusCode::NOT_FOUND);
    }
    SECTION("storage failure and a malformed record") {
        h.chain.raw = [](uint32_t, uint32_t) { return std::unexpected(database::result_code::other); };
        CHECK(client(h.port).block(as_bytes(hash)).status.error_code() == grpc::StatusCode::INTERNAL);
        h.chain.raw = [](uint32_t, uint32_t) {
            return std::expected<std::vector<data_chunk>, database::result_code>(std::vector<data_chunk>{data_chunk(10)});
        };
        CHECK(client(h.port).block(as_bytes(hash)).status.error_code() == grpc::StatusCode::INTERNAL);
    }
}

TEST_CASE("grpc GetBlock and GetTransaction reject malformed hashes without touching the chain", "[grpc chain]") {
    harness h;
    for (auto const length : {0, 1, 31, 33, 64}) {
        auto const bad = std::string(size_t(length), 'a');
        auto const block = client(h.port).block(bad);
        CHECK(block.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
        CHECK(block.status.error_message().find("32 bytes") != std::string::npos);
        auto const tx = client(h.port).transaction(bad);
        CHECK(tx.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    }
    // A hex string is the classic mistake: 64 characters, but not 32 bytes of hash.
    auto const hex = encode_hash(domain::chain::block::genesis_mainnet().hash());
    CHECK(client(h.port).block(hex).status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);

    CHECK(h.chain.threads.empty());
    CHECK(h.chain.requested.empty());
}

TEST_CASE("grpc chain errors keep their meaning", "[grpc chain]") {
    harness h;
    auto const hash = as_bytes(null_hash);

    h.chain.height_of = [](hash_digest const&) { return std::unexpected(kth::code(error::service_stopped)); };
    CHECK(client(h.port).block(hash).status.error_code() == grpc::StatusCode::UNAVAILABLE);

    h.chain.height_of = [](hash_digest const&) { return std::unexpected(kth::code(error::operation_failed)); };
    auto const failed = client(h.port).block(hash);
    CHECK(failed.status.error_code() == grpc::StatusCode::INTERNAL);
    CHECK(failed.status.error_message().find("block lookup") != std::string::npos);
}

TEST_CASE("grpc GetTransaction distinguishes confirmed from mempool from unknown", "[grpc chain]") {
    harness h;
    auto const genesis = domain::chain::block::genesis_mainnet();
    auto const coinbase = genesis.transactions().front();
    auto const tx = std::make_shared<domain::message::transaction const>(coinbase);
    auto const expected = as_bytes(to_data_chunk(static_cast<domain::chain::transaction const&>(coinbase), true));
    auto const id = coinbase.hash();

    SECTION("confirmed carries height and position") {
        h.chain.confirmed = [&](hash_digest const&) {
            return std::expected<std::tuple<fake_chain::tx_ptr, size_t, size_t>, kth::code>(
                std::tuple{tx, size_t{3}, size_t{500}});   // (transaction, index, height)
        };
        auto const reply = client(h.port).transaction(as_bytes(id));
        REQUIRE(reply.status.ok());
        CHECK(reply.response.raw_transaction() == expected);
        REQUIRE(reply.response.has_confirmation());
        CHECK(reply.response.confirmation().block_height() == 500);
        CHECK(reply.response.confirmation().index_in_block() == 3);
    }
    SECTION("a mempool transaction has no confirmation") {
        h.chain.pooled = [&](hash_digest const&) {
            return std::expected<fake_chain::tx_ptr, kth::code>(tx);
        };
        auto const reply = client(h.port).transaction(as_bytes(id));
        REQUIRE(reply.status.ok());
        CHECK(reply.response.raw_transaction() == expected);
        CHECK_FALSE(reply.response.has_confirmation());
    }
    SECTION("unknown everywhere is NOT_FOUND") {
        CHECK(client(h.port).transaction(as_bytes(id)).status.error_code() == grpc::StatusCode::NOT_FOUND);
    }
    SECTION("a failing confirmed lookup is not mistaken for absence") {
        h.chain.confirmed = [](hash_digest const&) { return std::unexpected(kth::code(error::operation_failed)); };
        h.chain.pooled = [&](hash_digest const&) { return std::expected<fake_chain::tx_ptr, kth::code>(tx); };
        CHECK(client(h.port).transaction(as_bytes(id)).status.error_code() == grpc::StatusCode::INTERNAL);
    }
}

TEST_CASE("grpc GetBlock larger than the response limit is refused and not truncated", "[grpc chain]") {
    transport_options options;
    options.max_response_bytes = 100;   // below the 285 byte genesis block
    harness h(v1::NETWORK_MAINNET, options);
    auto const genesis = domain::chain::block::genesis_mainnet();
    auto const body = to_data_chunk(static_cast<domain::chain::block const&>(genesis));
    h.chain.height_of = [](hash_digest const&) { return std::expected<size_t, kth::code>(0); };
    h.chain.block_hash = [&](size_t) { return std::expected<hash_digest, int>(genesis.hash()); };
    h.chain.raw = [&](uint32_t, uint32_t) {
        return std::expected<std::vector<data_chunk>, database::result_code>(std::vector<data_chunk>{body});
    };
    auto const reply = client(h.port).block(as_bytes(genesis.hash()));
    CHECK(reply.status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
    CHECK(reply.status.error_message().find("100 byte limit") != std::string::npos);
}

TEST_CASE("grpc GetBlock reads only max_block_reads bodies at once", "[grpc chain]") {
    harness h(v1::NETWORK_MAINNET, {}, 1);
    auto const genesis = domain::chain::block::genesis_mainnet();
    auto const body = to_data_chunk(static_cast<domain::chain::block const&>(genesis));
    auto const hash = genesis.hash();
    h.chain.height_of = [](hash_digest const&) { return std::expected<size_t, kth::code>(0); };
    h.chain.block_hash = [hash](size_t) { return std::expected<hash_digest, int>(hash); };
    // The first read waits on the disk until released; the control knows it
    // started when it reaches the disk.
    std::promise<void> reading;
    std::promise<void> release;
    auto const released = release.get_future().share();
    auto first_read = std::make_shared<bool>(true);
    h.chain.raw = [&, released, first_read](uint32_t, uint32_t) {
        if (*first_read) {
            *first_read = false;
            reading.set_value();
            released.wait();
        }
        return std::expected<std::vector<data_chunk>, database::result_code>(std::vector<data_chunk>{body});
    };

    auto first = std::async(std::launch::async, [&] { return client(h.port).block(as_bytes(hash)); });
    reading.get_future().wait();
    // One body is being read: the next is refused, not queued behind it.
    CHECK(client(h.port).block(as_bytes(hash)).status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
    // Other calls are not held up by it.
    CHECK(client(h.port).chain_info().status.ok());

    release.set_value();
    auto const answered = first.get();
    REQUIRE(answered.status.ok());
    CHECK(answered.response.raw_block() == as_bytes(body));
    // And the slot is free again.
    CHECK(client(h.port).block(as_bytes(hash)).status.ok());
}

TEST_CASE("grpc SubmitTransaction hands the decoded transaction to the chain thread and answers its hash", "[grpc chain]") {
    harness h;
    auto const coinbase = domain::chain::block::genesis_mainnet().transactions().front();
    auto const wire = to_data_chunk(coinbase, /*wire*/ true);
    std::vector<hash_digest> submitted;
    h.submit = [&](grpc_rpc::transaction_ptr tx) {
        submitted.push_back(tx->hash());
        return result<hash_digest>(tx->hash());
    };

    auto const reply = client(h.port).submit(as_bytes(wire));
    REQUIRE(reply.status.ok());
    // Internal byte order, like every hash on this API.
    CHECK(reply.response.hash() == as_bytes(coinbase.hash()));

    REQUIRE(submitted.size() == 1);
    CHECK(submitted[0] == coinbase.hash());
    REQUIRE(h.chain.threads.size() == 1);
    CHECK(h.chain.threads[0] == h.chain_thread);
}

TEST_CASE("grpc SubmitTransaction rejects bytes that are not one transaction without touching the chain", "[grpc chain]") {
    harness h;
    auto const coinbase = domain::chain::block::genesis_mainnet().transactions().front();
    auto const wire = as_bytes(to_data_chunk(coinbase, /*wire*/ true));

    for (auto const& bad : {std::string{}, std::string(1, '\0'), std::string(64, '\xff'),
                            wire.substr(0, wire.size() - 1), wire + std::string(1, '\0'),
                            encode_base16(to_data_chunk(coinbase, /*wire*/ true))}) {
        auto const reply = client(h.port).submit(bad);
        CHECK(reply.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
        CHECK(reply.status.error_message().find("one serialized transaction") != std::string::npos);
    }
    CHECK(h.chain.threads.empty());
}

TEST_CASE("grpc SubmitTransaction tells every refusal apart", "[grpc chain]") {
    harness h;
    auto const coinbase = domain::chain::block::genesis_mainnet().transactions().front();
    auto const wire = as_bytes(to_data_chunk(coinbase, /*wire*/ true));
    using node::rpc::tx_submit_error;

    auto const refused_as = [&](tx_submit_error kind) {
        h.submit = [kind](grpc_rpc::transaction_ptr) {
            return result<hash_digest>(std::unexpected(to_status(node::rpc::tx_submit_failure{kind, "the reason"})));
        };
        auto const reply = client(h.port).submit(wire);
        CHECK(reply.status.error_message().find("the reason") != std::string::npos);
        return reply.status.error_code();
    };
    CHECK(refused_as(tx_submit_error::missing_inputs) == grpc::StatusCode::NOT_FOUND);
    CHECK(refused_as(tx_submit_error::in_chain) == grpc::StatusCode::ALREADY_EXISTS);
    CHECK(refused_as(tx_submit_error::pool_conflict) == grpc::StatusCode::ABORTED);
    CHECK(refused_as(tx_submit_error::rejected) == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(refused_as(tx_submit_error::unanswered) == grpc::StatusCode::UNAVAILABLE);
    CHECK(refused_as(tx_submit_error::chain_unreadable) == grpc::StatusCode::INTERNAL);
}

TEST_CASE("grpc SubmitTransaction admits a request of the largest transaction size and refuses a larger one", "[grpc chain]") {
    harness h;
    // Not transactions, so the handler's own answer tells them from the
    // transport's: the first reached the handler, the second never did.
    auto const largest = client(h.port).submit(std::string(max_tx_size, 'j'));
    CHECK(largest.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    auto const beyond = client(h.port).submit(std::string(transport_options{}.max_request_bytes + 1, 'j'));
    CHECK(beyond.status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
    CHECK(h.chain.threads.empty());
}

TEST_CASE("grpc SubmitTransaction is not offered by a reader that cannot submit", "[grpc chain]") {
    harness h(v1::NETWORK_MAINNET, {}, default_max_block_reads, /*with_submit*/ false);
    auto const coinbase = domain::chain::block::genesis_mainnet().transactions().front();
    auto const reply = client(h.port).submit(as_bytes(to_data_chunk(coinbase, /*wire*/ true)));
    CHECK(reply.status.error_code() == grpc::StatusCode::UNIMPLEMENTED);
    // The reads are served all the same.
    CHECK(client(h.port).chain_info().status.ok());
}

// ---- mining ------------------------------------------------------------------

namespace {

domain::chain::transaction spend_of(std::vector<domain::chain::output_point> const& spent, uint64_t value) {
    domain::chain::input::list ins;
    for (auto const& point : spent) {
        ins.emplace_back(point, domain::chain::script{}, 0xffffffffu);
    }
    domain::chain::output::list outs;
    outs.emplace_back(value, domain::chain::script{}, domain::chain::token_data_opt{});
    outs.emplace_back(value, domain::chain::script{}, domain::chain::token_data_opt{});
    return domain::chain::transaction{2u, 0u, std::move(ins), std::move(outs)};
}

// A template of three transactions: the second spends the first, the third
// spends the first twice and the second once.
node::rpc::block_work sample_work(bool with_progress) {
    hash_digest outside{};
    outside[0] = 0x42;
    auto const first = std::make_shared<domain::message::transaction const>(
        spend_of({{outside, 0}}, 5000));
    auto const second = std::make_shared<domain::message::transaction const>(
        spend_of({{first->hash(), 0}}, 4000));
    auto const third = std::make_shared<domain::message::transaction const>(
        spend_of({{first->hash(), 1}, {second->hash(), 0}, {second->hash(), 1}}, 3000));
    blockchain::block_template selection{{first, second, third}, 600, 900, 7,
        {{100, 1}, {200, 2}, {300, 4}}};
    hash_digest previous{};
    previous[31] = 0x77;
    node::rpc::block_work work{blockchain::mining_template{0x20000000, previous, 801, 0x1d00ffff, 1000, 1500,
        625000600, 32000000, 226950, std::move(selection), 9}, std::nullopt};
    if (with_progress) {
        work.progress = node::rpc::chain_progress{4807, 600, 600};
    }
    return work;
}

domain::chain::block coinbase_only_block() {
    auto const genesis = domain::chain::block::genesis_regtest();
    return domain::chain::block{genesis.header(),
        domain::chain::transaction::list{genesis.transactions().front()}};
}

} // namespace

TEST_CASE("grpc GetBlockTemplate carries what getblocktemplate does, transactions included", "[grpc chain][grpc mining]") {
    harness h;
    h.work = [] { return result<node::rpc::block_work>(sample_work(true)); };
    auto const reply = client(h.port).block_template();
    REQUIRE(reply.status.ok());
    auto const expected = sample_work(true);
    auto const& next = reply.response.next_block();
    CHECK(next.version() == 0x20000000u);
    CHECK(next.previous_block_hash() == as_bytes(expected.tmpl.previous_block_hash));
    CHECK(next.height() == 801u);
    CHECK(next.bits() == 0x1d00ffffu);
    CHECK(next.target() == as_bytes(to_hash_digest(domain::chain::compact::from_compact(0x1d00ffff)->big())));
    CHECK(next.min_time() == 1000u);
    CHECK(next.current_time() == 1500u);
    CHECK(next.coinbase_value() == 625000600u);
    CHECK(next.size_limit() == 32000000u);
    CHECK(next.sigchecks_limit() == 226950u);
    REQUIRE(next.has_progress());
    CHECK(next.progress().ticks() == 4807u);
    CHECK(next.progress().target_time() == 600u);

    auto const& txs = expected.tmpl.selection.txs;
    REQUIRE(reply.response.transactions_size() == 3);
    std::vector<std::vector<uint64_t>> const depends{{}, {1}, {1, 2}};
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        auto const& tx = reply.response.transactions(i);
        CHECK(tx.raw_transaction() == as_bytes(to_data_chunk(*txs[size_t(i)], /*wire*/ true)));
        CHECK(tx.hash() == as_bytes(txs[size_t(i)]->hash()));
        CHECK(std::vector<uint64_t>(tx.depends().begin(), tx.depends().end()) == depends[size_t(i)]);
        CHECK(tx.fee() == uint64_t(100 * (i + 1)));
        CHECK(tx.sigchecks() == (i == 2 ? 4u : uint64_t(i + 1)));
    }
    CHECK(h.chain.threads == std::vector<std::thread::id>{h.chain_thread});

    // A build without CHIP-2025-03 progress leaves the field out.
    h.work = [] { return result<node::rpc::block_work>(sample_work(false)); };
    auto const plain = client(h.port).block_template();
    REQUIRE(plain.status.ok());
    CHECK_FALSE(plain.response.next_block().has_progress());
}

TEST_CASE("grpc GetBlockTemplateLight names the job and the coinbase merkle branch", "[grpc chain][grpc mining]") {
    harness h;
    h.work = [] { return result<node::rpc::block_work>(sample_work(false)); };
    h.job_id = "light-job-7";
    auto const reply = client(h.port).block_template_light();
    REQUIRE(reply.status.ok());
    CHECK(reply.response.job_id() == "light-job-7");
    CHECK(reply.response.next_block().height() == 801u);
    auto const branch = mining::coinbase_merkle_branch(sample_work(false).tmpl.selection.txs);
    REQUIRE(reply.response.merkle_branch_size() == int(branch.size()));
    REQUIRE(branch.size() == 2u);
    for (size_t i = 0; i < branch.size(); ++i) {
        CHECK(reply.response.merkle_branch(int(i)) == as_bytes(branch[i]));
    }
    CHECK(h.chain.threads == std::vector<std::thread::id>{h.chain_thread});
}

TEST_CASE("grpc template failures keep their meaning", "[grpc chain][grpc mining]") {
    harness h;
    for (auto const code : {status_code::unavailable, status_code::internal}) {
        h.work = [code] { return result<node::rpc::block_work>(std::unexpected(rpc_status{code, "why"})); };
        auto const expected = code == status_code::unavailable
            ? grpc::StatusCode::UNAVAILABLE : grpc::StatusCode::INTERNAL;
        CHECK(client(h.port).block_template().status.error_code() == expected);
        CHECK(client(h.port).block_template_light().status.error_code() == expected);
    }
}

TEST_CASE("grpc mining outcomes map one to one onto the API", "[grpc chain][grpc mining]") {
    CHECK(to_status(node::rpc::mining_failure{node::rpc::mining_error::unavailable, "behind"}).code == status_code::unavailable);
    CHECK(to_status(node::rpc::mining_failure{node::rpc::mining_error::internal, "broken"}).code == status_code::internal);
    CHECK(to_status(node::rpc::block_submit_failure{node::rpc::block_submit_error::stopping, "stopping"}).code == status_code::unavailable);
    CHECK(to_status(node::rpc::block_submit_failure{node::rpc::block_submit_error::unanswered, "store"}).code == status_code::internal);
    CHECK(to_status(node::rpc::block_submit_failure{node::rpc::block_submit_error::unanswered, "store"}).message == "store");
    CHECK(to_proto(node::rpc::block_verdict::accepted) == v1::BLOCK_VERDICT_ACCEPTED);
    CHECK(to_proto(node::rpc::block_verdict::duplicate) == v1::BLOCK_VERDICT_DUPLICATE);
    CHECK(to_proto(node::rpc::block_verdict::duplicate_invalid) == v1::BLOCK_VERDICT_DUPLICATE_INVALID);
    CHECK(to_proto(node::rpc::block_verdict::duplicate_inconclusive) == v1::BLOCK_VERDICT_DUPLICATE_INCONCLUSIVE);
    CHECK(to_proto(node::rpc::block_verdict::inconclusive) == v1::BLOCK_VERDICT_INCONCLUSIVE);
    CHECK(to_proto(node::rpc::block_verdict::rejected) == v1::BLOCK_VERDICT_REJECTED);
}

TEST_CASE("grpc SubmitBlock hands the decoded block to the chain thread and answers the verdict", "[grpc chain][grpc mining]") {
    harness h;
    auto const block = domain::chain::block::genesis_regtest();
    auto const wire = as_bytes(to_data_chunk(block));
    std::vector<std::pair<node::rpc::block_verdict, v1::BlockVerdict>> const verdicts{
        {node::rpc::block_verdict::accepted, v1::BLOCK_VERDICT_ACCEPTED},
        {node::rpc::block_verdict::duplicate, v1::BLOCK_VERDICT_DUPLICATE},
        {node::rpc::block_verdict::duplicate_invalid, v1::BLOCK_VERDICT_DUPLICATE_INVALID},
        {node::rpc::block_verdict::duplicate_inconclusive, v1::BLOCK_VERDICT_DUPLICATE_INCONCLUSIVE},
        {node::rpc::block_verdict::inconclusive, v1::BLOCK_VERDICT_INCONCLUSIVE},
        {node::rpc::block_verdict::rejected, v1::BLOCK_VERDICT_REJECTED},
    };
    for (auto const& [verdict, expected] : verdicts) {
        CAPTURE(int(verdict));
        h.judge = [verdict](domain::message::block const&) {
            return result<node::rpc::block_outcome>(node::rpc::block_outcome{verdict, "reason-" + std::to_string(int(verdict))});
        };
        auto const reply = client(h.port).submit_block(wire);
        REQUIRE(reply.status.ok());
        CHECK(reply.response.verdict() == expected);
        CHECK(reply.response.reason() == "reason-" + std::to_string(int(verdict)));
        CHECK(reply.response.hash() == as_bytes(block.hash()));
    }
    REQUIRE(h.submitted.size() == verdicts.size());
    CHECK(h.submitted.front()->hash() == block.hash());
    CHECK(h.submitted.front()->transactions().size() == 1u);
    for (auto const& id : h.chain.threads) {
        CHECK(id == h.chain_thread);
    }

    // A failure carries the reader's status.
    h.judge = [](domain::message::block const&) {
        return result<node::rpc::block_outcome>(std::unexpected(rpc_status{status_code::unavailable, "stopping"}));
    };
    CHECK(client(h.port).submit_block(wire).status.error_code() == grpc::StatusCode::UNAVAILABLE);
}

TEST_CASE("grpc SubmitBlock rejects bytes that are not a block without touching the chain", "[grpc chain][grpc mining]") {
    harness h;
    auto const block = domain::chain::block::genesis_regtest();
    auto const wire = as_bytes(to_data_chunk(block));
    // A block whose only transaction is not a coinbase.
    hash_digest outside{};
    outside[0] = 0x42;
    domain::chain::block const no_coinbase{block.header(),
        domain::chain::transaction::list{spend_of({{outside, 0}}, 1000)}};
    for (auto const& bytes : {std::string(), std::string("junk"), wire.substr(0, wire.size() - 1),
            wire + std::string(1, '\0'), as_bytes(to_data_chunk(no_coinbase))}) {
        CAPTURE(bytes.size());
        auto const reply = client(h.port).submit_block(bytes);
        CHECK(reply.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    }
    CHECK(h.chain.threads.empty());
    CHECK(h.submitted.empty());
}

TEST_CASE("grpc SubmitBlockLight passes the solved header and coinbase with the job", "[grpc chain][grpc mining]") {
    harness h;
    auto const solved = coinbase_only_block();
    auto const wire = as_bytes(to_data_chunk(solved));
    h.judge = [](domain::message::block const&) {
        return result<node::rpc::block_outcome>(node::rpc::block_outcome{node::rpc::block_verdict::rejected, "high-hash"});
    };
    auto const reply = client(h.port).submit_block_light(wire, "job-9");
    REQUIRE(reply.status.ok());
    CHECK(reply.response.verdict() == v1::BLOCK_VERDICT_REJECTED);
    CHECK(reply.response.reason() == "high-hash");
    CHECK(reply.response.hash() == as_bytes(solved.hash()));
    REQUIRE(h.submitted.size() == 1u);
    CHECK(h.submitted.front()->hash() == solved.hash());
    CHECK(h.jobs_asked == std::vector<std::string>{"job-9"});

    // The node's own answer for a job it does not have.
    h.judge = [](domain::message::block const&) {
        return result<node::rpc::block_outcome>(std::unexpected(rpc_status{status_code::not_found, "job_id not found or expired"}));
    };
    CHECK(client(h.port).submit_block_light(wire, "gone").status.error_code() == grpc::StatusCode::NOT_FOUND);

    // A header with no coinbase, and bytes that are not a block, never reach the chain.
    auto const before = h.chain.threads.size();
    domain::chain::block const header_only{solved.header(), domain::chain::transaction::list{}};
    CHECK(client(h.port).submit_block_light(as_bytes(to_data_chunk(header_only)), "job-9").status.error_code()
        == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(client(h.port).submit_block_light("junk", "job-9").status.error_code()
        == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(h.chain.threads.size() == before);
}

TEST_CASE("grpc SubmitBlock admits a request of the largest peer message and refuses a larger one", "[grpc chain][grpc mining]") {
    harness h;
    // Not blocks, so the handler's own answer tells them from the transport's:
    // the first reached the handler, the second never did.
    auto const largest = client(h.port).submit_block(std::string(max_payload_size, 'j'));
    CHECK(largest.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    auto const beyond = client(h.port).submit_block(std::string(transport_options{}.max_request_bytes + 1, 'j'));
    CHECK(beyond.status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
    CHECK(h.chain.threads.empty());
}

TEST_CASE("grpc mining is not offered by a reader without it", "[grpc chain][grpc mining]") {
    harness h(v1::NETWORK_MAINNET, {}, default_max_block_reads, /*with_submit*/ true, /*with_mining*/ false);
    auto const wire = as_bytes(to_data_chunk(domain::chain::block::genesis_regtest()));
    CHECK(client(h.port).block_template().status.error_code() == grpc::StatusCode::UNIMPLEMENTED);
    CHECK(client(h.port).block_template_light().status.error_code() == grpc::StatusCode::UNIMPLEMENTED);
    CHECK(client(h.port).submit_block(wire).status.error_code() == grpc::StatusCode::UNIMPLEMENTED);
    CHECK(client(h.port).submit_block_light(wire, "job").status.error_code() == grpc::StatusCode::UNIMPLEMENTED);
    // The reads are served all the same.
    CHECK(client(h.port).chain_info().status.ok());
}

TEST_CASE("grpc WatchMiningWork streams initial, mempool and tip updates and suppresses spurious rings", "[grpc chain][grpc mining]") {
    harness h;
    auto const tip1 = domain::chain::block::genesis_mainnet().hash();
    auto const tip2 = domain::chain::block::genesis_regtest().hash();
    std::atomic<bool> use_second_tip{false};
    h.chain.published = [&] {
        return std::make_shared<fake_chain::view const>(
            use_second_tip.load() ? fake_chain::view{tip2, 791} : fake_chain::view{tip1, 790});
    };

    grpc::ClientContext ctx1;
    auto r1 = client(h.port).watch_mining_work(ctx1);
    v1::MiningWorkEvent ev1;
    REQUIRE(r1->Read(&ev1));
    CHECK(ev1.change() == v1::MINING_WORK_CHANGE_INITIAL);
    CHECK(ev1.block_height() == 790u);
    CHECK(ev1.best_block_hash() == as_bytes(tip1));

    grpc::ClientContext ctx2;
    auto r2 = client(h.port).watch_mining_work(ctx2);
    v1::MiningWorkEvent ev2;
    REQUIRE(r2->Read(&ev2));
    CHECK(ev2.change() == v1::MINING_WORK_CHANGE_INITIAL);
    CHECK(ev2.block_height() == 790u);

    // A ring that moved nothing emits nothing: both streams read the same tip
    // and generation again before the mempool moves, so the next event either
    // reads is the MEMPOOL one.
    h.await_snapshot_reads(2);
    REQUIRE(h.work_changes.try_send(std::monostate{}));
    h.await_snapshot_reads(4);
    h.mempool_gen.store(2);
    REQUIRE(h.work_changes.try_send(std::monostate{}));

    REQUIRE(r1->Read(&ev1));
    CHECK(ev1.change() == v1::MINING_WORK_CHANGE_MEMPOOL);
    CHECK(ev1.block_height() == 790u);
    CHECK(ev1.best_block_hash() == as_bytes(tip1));

    REQUIRE(r2->Read(&ev2));
    CHECK(ev2.change() == v1::MINING_WORK_CHANGE_MEMPOOL);
    CHECK(ev2.block_height() == 790u);

    // Simultaneous tip and mempool movement reports TIP.
    use_second_tip.store(true);
    h.mempool_gen.store(3);
    (void)h.work_changes.try_send(std::monostate{});

    REQUIRE(r1->Read(&ev1));
    CHECK(ev1.change() == v1::MINING_WORK_CHANGE_TIP);
    CHECK(ev1.block_height() == 791u);
    CHECK(ev1.best_block_hash() == as_bytes(tip2));

    REQUIRE(r2->Read(&ev2));
    CHECK(ev2.change() == v1::MINING_WORK_CHANGE_TIP);
    CHECK(ev2.block_height() == 791u);
    CHECK(ev2.best_block_hash() == as_bytes(tip2));

    for (auto const& id : h.chain.threads) {
        CHECK(id == h.chain_thread);
    }

    ctx1.TryCancel();
    ctx2.TryCancel();
    while (r1->Read(&ev1)) {}
    while (r2->Read(&ev2)) {}
    (void)r1->Finish();
    (void)r2->Finish();
}

TEST_CASE("grpc WatchMiningWork sends nothing while a block is being connected", "[grpc chain][grpc mining]") {
    auto const tip1 = domain::chain::block::genesis_mainnet().hash();
    auto const tip2 = domain::chain::block::genesis_regtest().hash();
    std::atomic<bool> connecting{false};
    std::atomic<bool> connected{false};
    auto const script = [&](harness& h) {
        h.chain.published = [&] {
            return std::make_shared<fake_chain::view const>(
                connected.load() ? fake_chain::view{tip2, 791} : fake_chain::view{tip1, 790});
        };
        h.work_snap = [&h, &connecting]() -> harness::snapshot_result {
            if (connecting.load()) {
                return std::unexpected(node::rpc::mining_failure{
                    node::rpc::mining_error::transition, "a block is being connected"});
            }
            auto const view = h.chain.chain_view();
            return node::rpc::work_snapshot{view->tip_hash, view->connected_tip_height, h.mempool_gen.load()};
        };
    };

    SECTION("a change read during the connection is not sent; the tip after it is") {
        harness h;
        script(h);
        grpc::ClientContext ctx;
        auto stream = client(h.port).watch_mining_work(ctx);
        v1::MiningWorkEvent event;
        REQUIRE(stream->Read(&event));
        CHECK(event.change() == v1::MINING_WORK_CHANGE_INITIAL);

        // The connection has removed its transactions from the mempool and
        // not published its tip yet.
        connecting = true;
        h.mempool_gen.store(2);
        REQUIRE(h.work_changes.try_send(std::monostate{}));
        h.await_snapshot_reads(2);

        // It ends: the tip is published and the transition's ring follows.
        connected = true;
        connecting = false;
        REQUIRE(h.work_changes.try_send(std::monostate{}));
        REQUIRE(stream->Read(&event));
        CHECK(event.change() == v1::MINING_WORK_CHANGE_TIP);
        CHECK(event.block_height() == 791u);
        CHECK(event.best_block_hash() == as_bytes(tip2));

        ctx.TryCancel();
        while (stream->Read(&event)) {}
        (void)stream->Finish();
    }

    SECTION("a stream opened during the connection starts once it ends") {
        connecting = true;
        harness h;
        script(h);
        grpc::ClientContext ctx;
        auto stream = client(h.port).watch_mining_work(ctx);
        h.await_snapshot_reads(1);

        connected = true;
        connecting = false;
        REQUIRE(h.work_changes.try_send(std::monostate{}));
        v1::MiningWorkEvent event;
        REQUIRE(stream->Read(&event));
        CHECK(event.change() == v1::MINING_WORK_CHANGE_INITIAL);
        CHECK(event.block_height() == 791u);
        CHECK(event.best_block_hash() == as_bytes(tip2));

        ctx.TryCancel();
        while (stream->Read(&event)) {}
        (void)stream->Finish();
    }
}

TEST_CASE("grpc WatchMiningWork reports UNAVAILABLE when chain snapshot fails and UNIMPLEMENTED when absent", "[grpc chain][grpc mining]") {
    {
        harness h;
        h.work_snap = [] {
            return harness::snapshot_result(std::unexpected(node::rpc::mining_failure{
                node::rpc::mining_error::unavailable, "chain not ready"}));
        };
        grpc::ClientContext ctx;
        auto reader = client(h.port).watch_mining_work(ctx);
        v1::MiningWorkEvent ev;
        CHECK_FALSE(reader->Read(&ev));
        CHECK(reader->Finish().error_code() == grpc::StatusCode::UNAVAILABLE);
    }
    {
        harness h(v1::NETWORK_MAINNET, {}, default_max_block_reads, /*with_submit*/ true,
            /*with_mining*/ true, /*with_work_stream*/ false);
        grpc::ClientContext ctx;
        auto reader = client(h.port).watch_mining_work(ctx);
        v1::MiningWorkEvent ev;
        CHECK_FALSE(reader->Read(&ev));
        CHECK(reader->Finish().error_code() == grpc::StatusCode::UNIMPLEMENTED);
    }
}
