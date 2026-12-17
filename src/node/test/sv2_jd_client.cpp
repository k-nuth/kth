// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include "sync_harness.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <kth/domain/chain/compact.hpp>
#include <kth/domain/chain/header.hpp>
#include <kth/domain/chain/output.hpp>
#include <kth/domain/chain/script.hpp>
#include <kth/domain/chain/transaction.hpp>
#include <kth/domain/wallet/cashaddr.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/node/full_node.hpp>
#include <kth/node/mining/work.hpp>
#include <kth/node/mining/work_changes.hpp>
#include <kth/node/p2p_node.hpp>
#include <kth/node/sv2/connection.hpp>
#include <kth/node/sv2/jd_client.hpp>
#include <kth/node/sv2/jd_messages.hpp>
#include <kth/node/sv2/mining_messages.hpp>
#include <kth/node/sv2/noise.hpp>
#include <kth/node/sv2/template_provider.hpp>
#include <kth/node/user_agent.hpp>

using namespace kth;
using namespace kth::node::sv2;
using namespace std::chrono_literals;

namespace {

noise_keypair keypair(uint8_t value) {
    hash_digest secret{};
    secret.back() = value;
    auto const key = noise_keypair::create(secret, {});
    REQUIRE(key);
    return *key;
}

template <typename Message>
constexpr uint16_t extension() {
    return framed_extension_type<Message>();
}

template <typename Message>
data_chunk frame(Message const& message) {
    auto const payload = to_data_chunk(message);
    auto bytes = to_data_chunk(message_header{extension<Message>(), Message::message_type,
        static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

template <typename Message>
Message decode(data_chunk const& bytes) {
    byte_reader source(bytes);
    auto const header = message_header::from_data(source);
    REQUIRE(header);
    REQUIRE(header->extension_type == extension<Message>());
    REQUIRE(header->msg_type == Message::message_type);
    REQUIRE(header->msg_length == source.remaining_size());
    auto const message = Message::from_data(source);
    REQUIRE(message);
    REQUIRE(source.is_exhausted());
    return *message;
}

struct operation {
    bool done = false;
    std::error_code error;
    size_t size = 0;
    data_chunk bytes;
};

// There are no worker threads. Each pending operation is driven only until a
// fixed deadline, including when an assertion unwinds and cleanup cancels it.
struct io_driver {
    // As in the node: the one consumer of the chain's doorbells, whose rings
    // reach the provider, or a client started on its own, through a
    // subscription each.
    node::mining::work_changes work_changes;
    std::future<void> work_changes_done;
    // What the listener gives its client: a bell rung on each change of the
    // mining work. One thread runs io, so it is used from one strand.
    node::mining::work_bell work;
    node::mining::doorbell work_ends{1};
    std::future<void> rings;
    // After what its coroutines wait on, so it is destroyed first.
    ::asio::io_context io;

    // Every subscription is made before this.
    void run_work_changes(blockchain::block_chain& chain) {
        work_changes_done = ::asio::co_spawn(io, work_changes.run(chain), ::asio::use_future);
    }

    template <typename Predicate>
    bool wait_until(Predicate predicate, std::chrono::milliseconds limit = 5s) {
        auto const end = std::chrono::steady_clock::now() + limit;
        while ( ! predicate() && std::chrono::steady_clock::now() < end) {
            io.restart();
            io.run_for(1ms);
        }
        return predicate();
    }

    template <typename T>
    void await(std::future<T>& future) {
        REQUIRE(wait_until([&] { return future.wait_for(0s) == std::future_status::ready; }));
    }

    std::shared_ptr<operation> begin_read(::asio::ip::tcp::socket& socket, size_t size,
        bool exact = true) {
        auto state = std::make_shared<operation>();
        state->bytes.resize(size);
        auto complete = [state](std::error_code error, size_t count) {
            state->error = error;
            state->size = count;
            state->bytes.resize(count);
            state->done = true;
        };
        if (exact) ::asio::async_read(socket, ::asio::buffer(state->bytes), complete);
        else socket.async_read_some(::asio::buffer(state->bytes), complete);
        return state;
    }

    data_chunk read(::asio::ip::tcp::socket& socket, size_t size, bool exact = true) {
        auto const state = begin_read(socket, size, exact);
        REQUIRE(wait_until([&] { return state->done; }));
        REQUIRE_FALSE(state->error);
        return state->bytes;
    }

    void write(::asio::ip::tcp::socket& socket, data_chunk bytes) {
        auto state = std::make_shared<operation>();
        state->bytes = std::move(bytes);
        ::asio::async_write(socket, ::asio::buffer(state->bytes),
            [state](std::error_code error, size_t count) {
                state->error = error;
                state->size = count;
                state->done = true;
            });
        REQUIRE(wait_until([&] { return state->done; }));
        REQUIRE_FALSE(state->error);
        REQUIRE(state->size == state->bytes.size());
    }

    void eof(::asio::ip::tcp::socket& socket) {
        auto const state = begin_read(socket, 1);
        REQUIRE(wait_until([&] { return state->done; }));
        REQUIRE(state->size == 0);
        REQUIRE(state->error == ::asio::error::eof);
    }
};

struct fake_upstream {
    io_driver& driver;
    ::asio::ip::tcp::acceptor acceptor;
    ::asio::ip::tcp::socket socket;
    std::shared_ptr<operation> accepted = std::make_shared<operation>();
    noise_keypair authority;
    std::optional<noise_transport> transport;
    std::deque<data_chunk> frames;
    uint16_t port = 0;

    fake_upstream(io_driver& driver, uint8_t authority_secret)
        : driver(driver)
        , acceptor(driver.io)
        , socket(driver.io)
        , authority(keypair(authority_secret))
    {
        std::error_code error;
        ::asio::ip::tcp::endpoint const endpoint(::asio::ip::address_v4::loopback(), 0);
        acceptor.open(endpoint.protocol(), error);
        REQUIRE_FALSE(error);
        acceptor.bind(endpoint, error);
        REQUIRE_FALSE(error);
        acceptor.listen(::asio::ip::tcp::socket::max_listen_connections, error);
        REQUIRE_FALSE(error);
        auto const bound = acceptor.local_endpoint(error);
        REQUIRE_FALSE(error);
        port = bound.port();
        REQUIRE(port != 0);
        acceptor.async_accept(socket, [state = accepted](std::error_code error) {
            state->error = error;
            state->done = true;
        });
    }

    ~fake_upstream() {
        std::error_code ignored;
        acceptor.close(ignored);
        socket.close(ignored);
    }

    void handshake() {
        REQUIRE(driver.wait_until([&] { return accepted->done; }));
        REQUIRE_FALSE(accepted->error);
        auto const first = driver.read(socket, noise_initiator::flight_size);
        auto const now = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        auto const static_key = keypair(3);
        auto const certificate = noise_certificate::sign(authority.secret(), static_key.public_key(),
            now - 60, now + 600);
        REQUIRE(certificate);
        noise_responder responder(keypair(2), static_key, *certificate);
        auto const second = responder.respond(first);
        REQUIRE(second);
        driver.write(socket, second->flight);
        transport.emplace(second->keys, false, u24_max);
    }

    template <typename Message>
    Message receive() {
        auto const end = std::chrono::steady_clock::now() + 5s;
        while (frames.empty() && std::chrono::steady_clock::now() < end) {
            auto const bytes = driver.read(socket, 8192, false);
            auto fed = transport->feed(bytes);
            REQUIRE(fed.status);
            for (auto& message : fed.frames) frames.push_back(std::move(message));
        }
        REQUIRE_FALSE(frames.empty());
        auto bytes = std::move(frames.front());
        frames.pop_front();
        return decode<Message>(bytes);
    }

    template <typename Message>
    void send(Message const& message) {
        send_plain(frame(message));
    }

    void send_plain(data_chunk plain) {
        auto const bytes = transport->encrypt_frame(plain);
        REQUIRE(bytes);
        // A protocol reply can straddle reads just like its encrypted tags.
        driver.write(socket, data_chunk(bytes->begin(), bytes->end() - 1));
        driver.write(socket, data_chunk(bytes->end() - 1, bytes->end()));
    }

    void finish_writing() {
        std::error_code error;
        socket.shutdown(::asio::ip::tcp::socket::shutdown_send, error);
        REQUIRE_FALSE(error);
    }
};

std::string payout_address() {
    data_chunk bytes(21, 0x11);
    bytes[0] = 0;
    data_chunk groups;
    uint32_t accumulator = 0;
    unsigned bits = 0;
    for (auto const byte : bytes) {
        accumulator = (accumulator << 8) | byte;
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            groups.push_back(uint8_t((accumulator >> bits) & 31));
        }
    }
    if (bits > 0) groups.push_back(uint8_t((accumulator << (5 - bits)) & 31));
    return domain::wallet::cashaddr::encode("bchreg", groups);
}

node::sv2_settings settings(fake_upstream const& pool, fake_upstream const& jds) {
    node::sv2_settings value;
    value.enabled = true;
    value.noise = false;
    value.port = 0;
    value.mining.enabled = true;
    value.mining.address = payout_address();
    value.jd.enabled = true;
    value.jd.mining_address = "127.0.0.1:" + std::to_string(pool.port);
    value.jd.jds_address = "127.0.0.1:" + std::to_string(jds.port);
    value.jd.mining_authority_public_key = noise_authority_key(pool.authority.public_key());
    value.jd.jds_authority_public_key = noise_authority_key(jds.authority.public_key());
    value.jd.user_identity = "account.worker";
    value.jd.mode = "full-template";
    value.jd.response_timeout_seconds = 3;
    return value;
}

::asio::awaitable<void> run_client(std::shared_ptr<jd_client> client) {
    co_await client->run();
}

::asio::awaitable<void> await_client_ready(std::shared_ptr<jd_client> client) {
    co_await client->wait_until_ready();
}

::asio::awaitable<int> receive_publication(std::shared_ptr<jd_client::publication_channel> channel) {
    co_return co_await channel->async_receive(::asio::use_awaitable);
}

struct client_fixture : io_driver {
    fake_upstream pool{*this, 4};
    fake_upstream jds{*this, 5};
    std::shared_ptr<jd_client> client;
    std::future<void> result;
    std::future<void> ready;

    ~client_fixture() {
        if (client) client->stop();
        work_ends.close();
        work_changes.stop();
        std::error_code ignored;
        pool.socket.close(ignored);
        jds.socket.close(ignored);
        for (auto* running : {&result, &rings, &work_changes_done}) {
            if (running->valid()) {
                (void)wait_until([&] { return running->wait_for(0s) == std::future_status::ready; }, 1s);
            }
        }
    }

    void start(node::sv2_settings const& configuration, blockchain::block_chain* chain = nullptr) {
        if (chain) {
            rings = ::asio::co_spawn(io, node::mining::ring_on_work_changes(
                work_changes.subscribe(), work, work_ends), ::asio::use_future);
            run_work_changes(*chain);
        }
        client = std::make_shared<jd_client>(configuration, io.get_executor(), chain,
            chain ? &work : nullptr);
        ready = ::asio::co_spawn(io, await_client_ready(client), ::asio::use_future);
        result = ::asio::co_spawn(io, run_client(client), ::asio::use_future);
    }

    void setup() {
        pool.handshake();
        jds.handshake();
        auto const mining = pool.receive<setup_connection>();
        REQUIRE(mining.protocol == setup_connection::protocol_mining);
        REQUIRE(mining.flags == (mining_flag_requires_work_selection | mining_flag_requires_version_rolling));
        REQUIRE(mining.min_version == 2);
        REQUIRE(mining.max_version == 2);
        REQUIRE(mining.endpoint_host == "127.0.0.1");
        REQUIRE(mining.endpoint_port == pool.port);
    }

    open_extended_mining_channel open() {
        pool.send(setup_connection_success{2, mining_flag_requires_extended_channels});
        auto const extensions = pool.receive<request_extensions>();
        REQUIRE(extensions.requested_extensions == std::vector<uint16_t>{large_templates_extension});
        pool.send(request_extensions_success{extensions.request_id, {large_templates_extension}});
        auto const request = pool.receive<open_extended_mining_channel>();
        REQUIRE(request.user_identity == "account.worker");
        REQUIRE(request.min_extranonce_size == jd_session::min_extranonce_size);
        return request;
    }

    void accept(open_extended_mining_channel const& request) {
        hash_digest target;
        target.fill(0xff);
        pool.send(open_extended_mining_channel_success{request.request_id, 7, target,
            jd_session::min_extranonce_size, data_chunk(8, 0x12), 8});
    }

    void finished(bool success) {
        await(result);
        REQUIRE_NOTHROW(result.get());
        await(ready);
        if (success) REQUIRE_NOTHROW(ready.get());
        else REQUIRE_THROWS_AS(ready.get(), std::system_error);
    }
};

template <typename Message>
Message receive_plain(io_driver& driver, ::asio::ip::tcp::socket& socket) {
    auto bytes = driver.read(socket, message_header::size);
    auto const header = from_data_chunk<message_header>(bytes);
    REQUIRE(header);
    REQUIRE(header->msg_length <= 65536);
    auto const payload = driver.read(socket, header->msg_length);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return decode<Message>(bytes);
}

struct plain_frame {
    message_header header;
    data_chunk bytes;
};

plain_frame read_plain_frame(io_driver& driver, ::asio::ip::tcp::socket& socket) {
    auto bytes = driver.read(socket, message_header::size);
    auto const header = from_data_chunk<message_header>(bytes);
    REQUIRE(header);
    REQUIRE(header->msg_length <= 65536);
    auto const payload = driver.read(socket, header->msg_length);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return {*header, std::move(bytes)};
}

void solo_job(io_driver& driver, uint16_t port, domain::chain::script const& payout) {
    ::asio::ip::tcp::socket miner(driver.io);
    auto connected = std::make_shared<operation>();
    miner.async_connect({::asio::ip::address_v4::loopback(), port},
        [connected](std::error_code error) { connected->error = error; connected->done = true; });
    REQUIRE(driver.wait_until([&] { return connected->done; }));
    REQUIRE_FALSE(connected->error);
    setup_connection setup;
    setup.protocol = setup_connection::protocol_mining;
    setup.min_version = 2;
    setup.max_version = 2;
    hash_digest target;
    target.fill(0xff);
    auto request = frame(setup);
    // With JD enabled a downstream channel rolls JD's fixed reserve.
    auto const channel = frame(open_extended_mining_channel{1, "miner", 0.f, target,
        node::mining::jd_downstream_extranonce_size});
    request.insert(request.end(), channel.begin(), channel.end());
    driver.write(miner, std::move(request));
    std::error_code error;
    miner.shutdown(::asio::ip::tcp::socket::shutdown_send, error);
    REQUIRE_FALSE(error);
    REQUIRE(receive_plain<setup_connection_success>(driver, miner).used_version == 2);
    auto const opened = receive_plain<open_extended_mining_channel_success>(driver, miner);
    auto const job = receive_plain<new_extended_mining_job>(driver, miner);
    auto const previous = receive_plain<mining_set_new_prev_hash>(driver, miner);
    REQUIRE(job.channel_id == opened.channel_id);
    REQUIRE(previous.job_id == job.job_id);
    auto coinbase = job.coinbase_tx_prefix;
    coinbase.insert(coinbase.end(), opened.extranonce_prefix.begin(), opened.extranonce_prefix.end());
    coinbase.insert(coinbase.end(), opened.extranonce_size, 0x44);
    coinbase.insert(coinbase.end(), job.coinbase_tx_suffix.begin(), job.coinbase_tx_suffix.end());
    byte_reader source(coinbase);
    auto const transaction = domain::chain::transaction::from_data(source, true);
    REQUIRE(transaction);
    REQUIRE(source.is_exhausted());
    REQUIRE(transaction->outputs().size() == 1);
    REQUIRE(transaction->outputs().front().script() == payout);
    REQUIRE(transaction->outputs().front().value() == 50 * uint64_t{100000000});
    driver.eof(miner);
}

// The provider's setup and first-channel deadlines never pass in these cases,
// so none depends on how fast it runs: a wait ends only when the operation
// that awaits it is cancelled. The deadlines these cases test are the JD
// client's own.
template_provider_clock provider_clock() {
    template_provider_clock clock;
    clock.wait = [](std::chrono::steady_clock::duration) -> ::asio::awaitable<void> {
        ::asio::steady_timer never(co_await ::asio::this_coro::executor,
            ::asio::steady_timer::time_point::max());
        (void)co_await never.async_wait(::asio::as_tuple(::asio::use_awaitable));
    };
    return clock;
}

::asio::awaitable<void> run_provider(std::shared_ptr<template_provider> provider,
    std::shared_ptr<test::chain_fixture> chain) {
    // Retain the chain through cancellation as well as the listener. A failing
    // assertion can otherwise destroy it while socket completions still run.
    (void)chain;
    co_await provider->run();
}

uint64_t const regtest_subsidy = 50 * uint64_t{100000000};

void seed_regtest(test::chain_fixture& chain) {
    auto const block = test::mine_block(domain::chain::block::genesis_regtest().hash(), 1,
        uint32_t(zulu_time()) - test::block_spacing, 0, {}, 0);
    std::vector<domain::chain::block> const blocks{block};
    REQUIRE(chain.organizer().add_headers(test::headers_of(blocks)).headers_added == 1);
    test::persist_headers(chain, blocks, 1);
    test::connect_bodies(chain, blocks, 1);
}

// With `local_admission`, the chain is started with the endpoint that
// block_chain::submit_block feeds, for a case whose solutions a
// submission_pipeline drains. Without it, a submission is refused at once
// instead of waiting for a coordinator that never runs.
std::shared_ptr<test::chain_fixture> started_chain(char const* tag, bool local_admission = false) {
    auto chain = std::make_shared<test::chain_fixture>(tag, 0);
    REQUIRE(chain->created());
    REQUIRE(chain->start(local_admission
        ? std::make_shared<blockchain::block_submission_channel>(4, 1) : nullptr));
    seed_regtest(*chain);
    return chain;
}

domain::chain::script pool_script() {
    short_hash hash{};
    hash.fill(0x22);
    return domain::chain::script(domain::chain::script::to_pay_public_key_hash_pattern(hash));
}

domain::chain::output::list pool_output_list() {
    return {{0, pool_script(), std::nullopt},
        {0, domain::chain::script(domain::chain::script::to_null_data_pattern(
            data_chunk{0x24})), std::nullopt}};
}

data_chunk output_bytes(domain::chain::output::list const& value) {
    size_t size = size_variable_integer(value.size());
    for (auto const& output : value) size += output.serialized_size(true);
    data_chunk bytes(size);
    byte_writer sink(bytes);
    REQUIRE(sink.write_size_little_endian(value.size()));
    for (auto const& output : value) REQUIRE(output.to_data(sink, true));
    return bytes;
}

domain::chain::output::list read_outputs(data_chunk const& bytes) {
    byte_reader source(bytes);
    auto const count = source.read_size_little_endian();
    REQUIRE(count);
    REQUIRE(*count <= 16);
    domain::chain::output::list value;
    for (size_t i = 0; i < *count; ++i) {
        auto output = domain::chain::output::from_data(source, true);
        REQUIRE(output);
        value.push_back(std::move(*output));
    }
    REQUIRE(source.is_exhausted());
    return value;
}

struct downstream_work {
    data_chunk prefix;
    uint16_t rollable = 0;
    new_extended_mining_job job;
    mining_set_new_prev_hash prev;
};

downstream_work read_activated(io_driver& driver, ::asio::ip::tcp::socket& socket,
    data_chunk prefix, open_extended_mining_channel_success const& opened) {
    std::optional<new_extended_mining_job> job;
    for (int frame_count = 0; frame_count < 6; ++frame_count) {
        auto bytes = driver.read(socket, message_header::size);
        auto const header = from_data_chunk<message_header>(bytes);
        REQUIRE(header);
        REQUIRE(header->msg_length <= 65536);
        auto const payload = driver.read(socket, header->msg_length);
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        if (header->msg_type == set_extranonce_prefix::message_type) {
            auto const message = decode<set_extranonce_prefix>(bytes);
            REQUIRE(message.channel_id == opened.channel_id);
            prefix = message.extranonce_prefix;
            continue;
        }
        if (header->msg_type == submit_shares_success::message_type) continue;
        if (header->msg_type == new_extended_mining_job::message_type) {
            job = decode<new_extended_mining_job>(bytes);
            REQUIRE(job->channel_id == opened.channel_id);
            REQUIRE_FALSE(job->ntime_start.has_value());
            continue;
        }
        if (header->msg_type == mining_set_new_prev_hash::message_type) {
            auto const prev = decode<mining_set_new_prev_hash>(bytes);
            REQUIRE(job);
            REQUIRE(prev.channel_id == opened.channel_id);
            REQUIRE(prev.job_id == job->job_id);
            return {std::move(prefix), opened.extranonce_size, std::move(*job), prev};
        }
        FAIL("unexpected downstream frame " << static_cast<unsigned>(header->msg_type));
    }
    FAIL("downstream job was not activated");
    return {};
}

domain::chain::transaction coinbase_from(downstream_work const& work) {
    auto raw = work.job.coinbase_tx_prefix;
    raw.insert(raw.end(), work.prefix.begin(), work.prefix.end());
    raw.insert(raw.end(), work.rollable, 0x44);
    raw.insert(raw.end(), work.job.coinbase_tx_suffix.begin(), work.job.coinbase_tx_suffix.end());
    byte_reader source(raw);
    auto tx = domain::chain::transaction::from_data(source, true);
    REQUIRE(tx);
    REQUIRE(source.is_exhausted());
    return std::move(*tx);
}

bool pays(domain::chain::transaction const& tx, domain::chain::script const& script, size_t outputs) {
    return tx.outputs().size() == outputs
        && tx.outputs().front().script() == script
        && tx.outputs().front().value() == regtest_subsidy
        && (outputs == 1 || tx.outputs().back().value() == 0);
}

struct miner_link {
    io_driver& driver;
    ::asio::ip::tcp::socket socket;
    open_extended_mining_channel_success opened;
    downstream_work work;

    miner_link(io_driver& driver, uint16_t port, float hash_rate = 0.f)
        : driver(driver)
        , socket(driver.io) {
        auto connected = std::make_shared<operation>();
        socket.async_connect({::asio::ip::address_v4::loopback(), port},
            [connected](std::error_code error) {
                connected->error = error;
                connected->done = true;
            });
        REQUIRE(driver.wait_until([&] { return connected->done; }));
        REQUIRE_FALSE(connected->error);
        setup_connection setup;
        setup.protocol = setup_connection::protocol_mining;
        setup.min_version = 2;
        setup.max_version = 2;
        hash_digest target;
        target.fill(0xff);
        driver.write(socket, frame(setup));
        REQUIRE(receive_plain<setup_connection_success>(driver, socket).used_version == 2);
        // With JD enabled a downstream channel rolls JD's fixed reserve.
        driver.write(socket, frame(open_extended_mining_channel{1, "miner", hash_rate, target,
            node::mining::jd_downstream_extranonce_size}));
        opened = receive_plain<open_extended_mining_channel_success>(driver, socket);
        REQUIRE(opened.request_id == 1);
        REQUIRE(opened.extranonce_size == node::mining::jd_downstream_extranonce_size);
        work = read_activated(driver, socket, opened.extranonce_prefix, opened);
    }

    ~miner_link() {
        std::error_code ignored;
        socket.close(ignored);
    }

    downstream_work next() {
        work = read_activated(driver, socket, work.prefix, opened);
        return work;
    }
};

struct provider_run {
    io_driver& driver;
    std::shared_ptr<template_provider> provider;
    std::future<void> result;
    uint16_t port = 0;

    provider_run(io_driver& driver, node::sv2_settings const& configuration,
        std::shared_ptr<test::chain_fixture> chain)
        : driver(driver) {
        provider = std::make_shared<template_provider>(configuration, driver.io.get_executor(),
            chain->chain(), driver.work_changes.subscribe(), std::nullopt, provider_clock(),
            ::asio::any_io_executor{}, domain::config::network::regtest);
        driver.run_work_changes(chain->chain());
        result = ::asio::co_spawn(driver.io, run_provider(provider, std::move(chain)), ::asio::use_future);
        auto listening = ::asio::co_spawn(driver.io, provider->wait_until_listening(), ::asio::use_future);
        REQUIRE(driver.wait_until([&] {
            return listening.wait_for(0s) == std::future_status::ready;
        }));
        port = listening.get();
        REQUIRE(port != 0);
    }

    ~provider_run() {
        if (provider) provider->stop();
        if (result.valid()) {
            (void)driver.wait_until([&] {
                return result.wait_for(0s) == std::future_status::ready;
            }, 2s);
        }
    }
};

// The orchestrator connects a share the mining session accepted as a block.
// It has to outlive the provider's stop and stop before the fixture's io.
struct submission_pipeline {
    struct node_state {
        kth::network::settings config;
        node::p2p_node network;

        static kth::network::settings settings(test::chain_fixture& chain) {
            kth::network::settings config;
            config.identifier = 0xdab5bffa;
            config.protocol_maximum = 70015;
            config.inbound_port = 0;
            config.inbound_connections = 0;
            config.outbound_connections = 0;
            config.threads = 1;
            config.hosts_file = chain.dir() / "hosts.dat";
            config.banlist_file = chain.dir() / "banlist.dat";
            config.peers_file = chain.dir() / "peers.dat";
            return config;
        }

        explicit node_state(test::chain_fixture& chain)
            : config(settings(chain))
            , network(config)
        {}
    };

    io_driver& driver;
    std::shared_ptr<node_state> state;
    std::future<void> done;

    submission_pipeline(io_driver& driver, test::chain_fixture& chain)
        : driver(driver)
        , state(std::make_shared<node_state>(chain)) {
        auto started = ::asio::co_spawn(driver.io, state->network.start(), ::asio::use_future);
        REQUIRE(driver.wait_until([&] {
            return started.wait_for(0s) == std::future_status::ready;
        }, 60s));
        REQUIRE(started.get() == error::success);
        done = ::asio::co_spawn(driver.io,
            node::sync::sync_orchestrator(chain.chain(), chain.organizer(), state->network,
                domain::config::network::regtest,
                [](std::string const& reason) { FAIL("sync failed: " << reason); },
                node::sync::node_header_walk_timing, &chain.chain().block_submissions()),
            ::asio::use_future);
    }

    ~submission_pipeline() {
        state->network.stop();
        if (done.valid()) {
            (void)driver.wait_until([&] {
                return done.wait_for(0s) == std::future_status::ready;
            }, 30s);
        }
    }
};

// A second JDS accept speaks Noise with the same authority as fake_upstream::handshake.
noise_transport handshake_responder(io_driver& driver, ::asio::ip::tcp::socket& socket,
    noise_keypair const& authority) {
    auto const first = driver.read(socket, noise_initiator::flight_size);
    auto const now = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    auto const static_key = keypair(3);
    auto const certificate = noise_certificate::sign(authority.secret(), static_key.public_key(),
        now - 60, now + 600);
    REQUIRE(certificate);
    noise_responder responder(keypair(2), static_key, *certificate);
    auto const second = responder.respond(first);
    REQUIRE(second);
    driver.write(socket, second->flight);
    return noise_transport(second->keys, false, u24_max);
}

template <typename Message>
Message receive_encrypted(io_driver& driver, ::asio::ip::tcp::socket& socket,
    noise_transport& transport) {
    std::deque<data_chunk> frames;
    auto const end = std::chrono::steady_clock::now() + 5s;
    while (frames.empty() && std::chrono::steady_clock::now() < end) {
        auto const bytes = driver.read(socket, 8192, false);
        auto fed = transport.feed(bytes);
        REQUIRE(fed.status);
        for (auto& message : fed.frames) frames.push_back(std::move(message));
    }
    REQUIRE_FALSE(frames.empty());
    return decode<Message>(frames.front());
}

void send_encrypted(io_driver& driver, ::asio::ip::tcp::socket& socket,
    noise_transport& transport, data_chunk plain) {
    auto const bytes = transport.encrypt_frame(plain);
    REQUIRE(bytes);
    // Same split as fake_upstream::send: a reply can straddle reads.
    driver.write(socket, data_chunk(bytes->begin(), bytes->end() - 1));
    driver.write(socket, data_chunk(bytes->end() - 1, bytes->end()));
}

// Both modes ask for payout outputs and for 0x4C54. Coinbase-only uses 0x4C54
// for coinbase chunks, not for the transaction list.
std::vector<uint16_t> requested_extensions(bool /*full_template*/) {
    return {requested_payout_outputs_extension, large_templates_extension};
}

// A full-template JDS that serves Bitcoin Cash grants 0x4C54, which that
// mode requires (CHIP-2026-12 Serving Bitcoin Cash). `grant` adds 0x5052.
void answer_extensions(client_fixture& fixture, bool grant, bool full_template = true) {
    auto const request = fixture.jds.receive<request_extensions>();
    REQUIRE(request.request_id == 1);
    REQUIRE(request.requested_extensions == requested_extensions(full_template));
    std::vector<uint16_t> granted;
    if (grant) granted.push_back(requested_payout_outputs_extension);
    if (full_template) granted.push_back(large_templates_extension);
    if (granted.empty()) {
        fixture.jds.send(request_extensions_error{request.request_id, {}, {}});
        return;
    }
    fixture.jds.send(request_extensions_success{request.request_id, granted});
}

void handshake_upstreams(client_fixture& fixture, bool full, hash_digest const* target = nullptr,
    bool grant = false) {
    fixture.pool.handshake();
    fixture.jds.handshake();
    (void)fixture.pool.receive<setup_connection>();
    auto const declaration = fixture.jds.receive<setup_connection>();
    REQUIRE(declaration.protocol == setup_connection::protocol_job_declaration);
    REQUIRE(declaration.flags == (full ? 1u : 0u));
    fixture.jds.send(setup_connection_success{2, 0});
    answer_extensions(fixture, grant, full);
    auto const request = fixture.open();
    if (target == nullptr) {
        fixture.accept(request);
        return;
    }
    fixture.pool.send(open_extended_mining_channel_success{request.request_id, 7, *target,
        jd_session::min_extranonce_size, data_chunk(8, 0x12), 8});
}

struct declared_template {
    declare_mining_job declaration;
    bool full = false;
    set_custom_mining_job custom;
    downstream_work pooled;
};

// `finish` false stops after DeclareMiningJob, before its Success. The pool
// coinbase is already published from the token, so the caller can refuse the
// declaration and watch the next job return to the solo payout.
declared_template declare_local_template(client_fixture& fixture, miner_link& miner,
    bool full, bool finish = true) {
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    REQUIRE(allocation.user_identifier == "account.worker");
    REQUIRE(allocation.request_id != 0);
    // Coinbase-only must not follow the token with DeclareMiningJob. Arm the
    // read before the token succeeds, while the JDS socket is still idle.
    std::shared_ptr<operation> quiet;
    if ( ! full) quiet = fixture.begin_read(fixture.jds.socket, 1);
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, output_bytes(pool_output_list())});
    declare_mining_job declaration{};
    if (full) {
        declaration = fixture.jds.receive<declare_mining_job>();
        REQUIRE(declaration.request_id == allocation.request_id);
        REQUIRE(declaration.mining_job_token == data_chunk{1, 2, 3});
        REQUIRE(declaration.excess_data.empty());
        REQUIRE(declaration.wtxid_list.empty());
        if ( ! finish) {
            auto const pooled = miner.next();
            REQUIRE(pooled.prefix.size() == 8 + node::mining::jd_allocation_size);
            REQUIRE(pooled.job.coinbase_tx_prefix == declaration.coinbase_tx_prefix);
            REQUIRE(pooled.job.coinbase_tx_suffix == declaration.coinbase_tx_suffix);
            REQUIRE(pays(coinbase_from(pooled), pool_script(), 2));
            return {std::move(declaration), full, {}, pooled};
        }
        fixture.jds.send(provide_missing_transactions{declaration.request_id, {}});
        auto const supplied = fixture.jds.receive<provide_missing_transactions_success>();
        REQUIRE(supplied.request_id == declaration.request_id);
        REQUIRE(supplied.transaction_list.empty());
        fixture.jds.send(declare_mining_job_success{declaration.request_id, {9, 8, 7}});
    }
    auto const custom = fixture.pool.receive<set_custom_mining_job>();
    if (quiet) {
        CHECK_FALSE(quiet->done);
        // Join the silence read before callers read the JDS socket again.
        std::error_code error;
        fixture.jds.socket.cancel(error);
        REQUIRE_FALSE(error);
        REQUIRE(fixture.wait_until([&] { return quiet->done; }));
    }
    REQUIRE(custom.channel_id == 7);
    REQUIRE(custom.request_id == allocation.request_id);
    REQUIRE(custom.mining_job_token == (full ? data_chunk{9, 8, 7} : data_chunk{1, 2, 3}));
    REQUIRE(custom.coinbase_tx_version == 1);
    REQUIRE(custom.coinbase_tx_input_sequence == 0xffffffffu);
    REQUIRE(custom.coinbase_tx_locktime == 0);
    REQUIRE(custom.merkle_path.empty());
    auto const paid = read_outputs(custom.coinbase_tx_outputs);
    REQUIRE(paid.size() == 2);
    REQUIRE(paid.front().value() == regtest_subsidy);
    REQUIRE(paid.front().script() == pool_script());
    REQUIRE(paid.back().value() == 0);
    auto const pooled = miner.next();
    REQUIRE(pooled.prefix.size() == 8 + node::mining::jd_allocation_size);
    REQUIRE(std::equal(pooled.prefix.begin(), pooled.prefix.begin() + 8,
        data_chunk(8, 0x12).begin()));
    REQUIRE(pooled.job.version == custom.version);
    REQUIRE(pooled.prev.prev_hash == custom.prev_hash);
    REQUIRE(pooled.prev.ntime_start == custom.ntime_start);
    REQUIRE(pooled.prev.nbits == custom.nbits);
    REQUIRE(pooled.job.merkle_path == custom.merkle_path);
    if (full) {
        REQUIRE(pooled.job.coinbase_tx_prefix == declaration.coinbase_tx_prefix);
        REQUIRE(pooled.job.coinbase_tx_suffix == declaration.coinbase_tx_suffix);
    }
    auto const tx = coinbase_from(pooled);
    REQUIRE(tx.inputs().size() == 1);
    auto const& script = tx.inputs().front().script().bytes();
    REQUIRE(script.size() >= custom.coinbase_prefix.size());
    REQUIRE(std::equal(custom.coinbase_prefix.begin(), custom.coinbase_prefix.end(), script.begin()));
    REQUIRE(pays(tx, pool_script(), 2));
    return {std::move(declaration), full, custom, pooled};
}

hash_digest share_hash(downstream_work const& work, data_chunk const& extranonce, uint32_t nonce) {
    auto raw = work.job.coinbase_tx_prefix;
    raw.insert(raw.end(), work.prefix.begin(), work.prefix.end());
    raw.insert(raw.end(), extranonce.begin(), extranonce.end());
    raw.insert(raw.end(), work.job.coinbase_tx_suffix.begin(), work.job.coinbase_tx_suffix.end());
    byte_reader source(raw);
    auto tx = domain::chain::transaction::from_data(source, true);
    REQUIRE(tx);
    REQUIRE(source.is_exhausted());
    auto root = tx->hash();
    for (auto const& sibling : work.job.merkle_path) {
        root = bitcoin_hash(build_chunk({root, sibling}));
    }
    domain::chain::header const header(work.job.version, work.prev.prev_hash, root,
        work.prev.ntime_start, work.prev.nbits, nonce);
    return domain::chain::hash(header);
}

bool meets_network_target(hash_digest const& hash, uint32_t bits) {
    auto const target = domain::chain::compact::from_compact(bits);
    REQUIRE(target);
    return to_uint256(hash) <= target->big();
}

uint32_t find_nonce(downstream_work const& work, data_chunk const& extranonce, bool block) {
    for (uint32_t nonce = 0; nonce < 10000; ++nonce) {
        auto const hash = share_hash(work, extranonce, nonce);
        if (meets_network_target(hash, work.prev.nbits) == block) return nonce;
    }
    FAIL("no regtest nonce matched the requested proof of work");
    return 0;
}

// A one-byte read that must not complete. Cancel it afterwards so the next
// read on this socket starts at a frame boundary. Used when a share must
// still be cached rather than forwarded.
void expect_idle(io_driver& driver, ::asio::ip::tcp::socket& socket) {
    auto quiet = driver.begin_read(socket, 1);
    REQUIRE_FALSE(driver.wait_until([&] { return quiet->done; }, 300ms));
    std::error_code error;
    socket.cancel(error);
    REQUIRE_FALSE(error);
    REQUIRE(driver.wait_until([&] { return quiet->done; }));
}

void require_no_reconnect(client_fixture& fixture) {
    ::asio::ip::tcp::socket retry(fixture.io);
    auto accepted = std::make_shared<operation>();
    fixture.pool.acceptor.async_accept(retry, [accepted](std::error_code error) {
        accepted->error = error;
        accepted->done = true;
    });
    ::asio::ip::tcp::socket jd_retry(fixture.io);
    auto jd_accepted = std::make_shared<operation>();
    fixture.jds.acceptor.async_accept(jd_retry, [jd_accepted](std::error_code error) {
        jd_accepted->error = error;
        jd_accepted->done = true;
    });
    CHECK_FALSE(fixture.wait_until([&] { return accepted->done; }, 50ms));
    CHECK_FALSE(jd_accepted->done);
}

// Swap the default logger for one that keeps what was written, including debug.
struct captured_log {
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink;
    std::shared_ptr<spdlog::logger> installed;
    std::shared_ptr<spdlog::logger> previous;

    captured_log()
        : sink(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(1024))
        , installed(std::make_shared<spdlog::logger>("captured", sink))
        , previous(spdlog::default_logger()) {
        installed->set_level(spdlog::level::trace);
        spdlog::set_default_logger(installed);
    }

    ~captured_log() { spdlog::set_default_logger(previous); }

    captured_log(captured_log const&) = delete;
    captured_log& operator=(captured_log const&) = delete;

    [[nodiscard]] size_t count(std::string_view needle) const {
        size_t n = 0;
        for (auto const& line : sink->last_formatted()) {
            if (line.find(needle) != std::string::npos) ++n;
        }
        return n;
    }
};

// SubmitShares.Success is 20 bytes. A 4-byte payload is a complete frame whose
// body still fails from_data, so the close comes from the parser rather than
// from the noise layer waiting for bytes that were never declared.
data_chunk truncated_share_success() {
    data_chunk payload(4, 0);
    payload[0] = 7;
    auto bytes = to_data_chunk(message_header{message_header::channel_msg_flag,
        submit_shares_success::message_type, static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

// SubmitShares.Error is two U32s and a U8 string, at least 9 bytes. Four bytes
// is a complete frame whose body still fails from_data, so the close comes
// from the parser rather than from the noise layer waiting for bytes that
// were never declared.
data_chunk truncated_share_error() {
    data_chunk payload(4, 0);
    payload[0] = 7;
    auto bytes = to_data_chunk(message_header{message_header::channel_msg_flag,
        submit_shares_error::message_type, static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

// UpdateChannel.Error is a U32 and a U8 string, at least 5 bytes. Channel 7's
// id alone is a complete frame whose body still fails from_data.
data_chunk truncated_update_error() {
    data_chunk payload(4, 0);
    payload[0] = 7;
    auto bytes = to_data_chunk(message_header{message_header::channel_msg_flag,
        update_channel_error::message_type, static_cast<uint32_t>(payload.size())});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

void require_solo_again(miner_link& miner, downstream_work const& pooled,
    domain::chain::script const& solo) {
    // The selection stays. The scriptSig does not: solo work puts the channel
    // generation and the original extranonce prefix back into the coinbase.
    auto const returned = miner.next();
    REQUIRE(pays(coinbase_from(returned), solo, 1));
    REQUIRE(returned.prefix == miner.opened.extranonce_prefix);
    REQUIRE(returned.prev.prev_hash == pooled.prev.prev_hash);
    REQUIRE(returned.job.merkle_path == pooled.job.merkle_path);
    REQUIRE(returned.job.job_id != pooled.job.job_id);
}

domain::chain::output::list paid_split(bool larger_first) {
    domain::chain::output low{1, domain::chain::script(data_chunk{0x51}, false), std::nullopt};
    domain::chain::output high{regtest_subsidy - 1,
        domain::chain::script(data_chunk{0x52}, false), std::nullopt};
    if (larger_first) return {std::move(high), std::move(low)};
    return {std::move(low), std::move(high)};
}

struct payout_round {
    request_payout_outputs request;
    declare_mining_job declaration;
    set_custom_mining_job custom;
    downstream_work pooled;
};

// The head and tag names every payout request carries, and the pool's
// answer: that head, then one push of a share-chain coinbase tag.
data_chunk answered_prefix(request_payout_outputs const& request) {
    auto const head = node::mining::payout_coinbase_script_head(request.height, request.request_id);
    REQUIRE(head);
    REQUIRE(request.coinbase_script_head == *head);
    REQUIRE(request.operator_name.empty());
    REQUIRE(request.node_subversion == node::get_user_agent({}));
    std::string_view const tag = "P2Poolv2\x0f" "Unknown\x0f" "Knuth 1.5.2\x0f" "q7x2k8";
    auto prefix = *head;
    prefix.push_back(uint8_t(tag.size()));
    prefix.insert(prefix.end(), tag.begin(), tag.end());
    return prefix;
}

// Sets up the verify node connection: Coinbase-Only Job Declaration, then
// RequestExtensions for Requested Payout Outputs, granted when `grant`.
// The verify connection asks for 0x4C54 as well, for outputs that come as
// 0x07 chunks. `large` grants it.
void open_verify(fake_upstream& verify, bool grant = true, bool large = false) {
    verify.handshake();
    auto const setup = verify.receive<setup_connection>();
    REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
    REQUIRE(setup.flags == 0u);
    REQUIRE(setup.endpoint_port == verify.port);
    verify.send(setup_connection_success{2, 0});
    auto const request = verify.receive<request_extensions>();
    REQUIRE(request.requested_extensions == std::vector<uint16_t>{
        requested_payout_outputs_extension, large_templates_extension});
    std::vector<uint16_t> granted;
    if (grant) granted.push_back(requested_payout_outputs_extension);
    if (large) granted.push_back(large_templates_extension);
    verify.send(request_extensions_success{request.request_id, granted});
}

// The VerifyPayoutOutputs for `request`, field by field, while the pool and
// the JDS have heard nothing more of the job.
void expect_verify_request(client_fixture& fixture, fake_upstream& verify,
    request_payout_outputs const& request) {
    auto const asked = verify.receive<verify_payout_outputs>();
    REQUIRE(asked.request_id == request.request_id);
    REQUIRE(asked.mining_job_token == request.mining_job_token);
    REQUIRE(asked.user_identifier == "account.worker");
    REQUIRE(asked.available_payout_value == request.available_payout_value);
    REQUIRE(asked.height == request.height);
    REQUIRE(asked.prev_hash == request.prev_hash);
    REQUIRE(asked.nbits == request.nbits);
    REQUIRE(asked.coinbase_script_head == request.coinbase_script_head);
    REQUIRE(asked.operator_name == request.operator_name);
    REQUIRE(asked.node_subversion == request.node_subversion);
    for (auto* socket : {&fixture.jds.socket, &fixture.pool.socket}) {
        auto quiet = fixture.begin_read(*socket, 1);
        CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 200ms));
        std::error_code error;
        socket->cancel(error);
        REQUIRE_FALSE(error);
        REQUIRE(fixture.wait_until([&] { return quiet->done; }));
    }
}

// With `verify`, the verify node gets the request and answers with the same
// outputs before anything is declared.
payout_round complete_payout(client_fixture& fixture, miner_link& miner, bool full,
    bool exact, size_t height, fake_upstream* verify = nullptr, bool verify_chunked = false) {
    REQUIRE(height > 0);
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    REQUIRE(allocation.user_identifier == "account.worker");
    auto const paid = paid_split( ! exact);
    auto const reserved = output_bytes(paid);
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, reserved});
    auto const request = fixture.jds.receive<request_payout_outputs>();
    REQUIRE(request.request_id == allocation.request_id);
    REQUIRE(request.mining_job_token == data_chunk{1, 2, 3});
    REQUIRE(request.available_payout_value == regtest_subsidy);
    REQUIRE(request.height == height);
    REQUIRE(request.prev_hash == miner.work.prev.prev_hash);
    REQUIRE(request.nbits == miner.work.prev.nbits);
    auto const prefix = answered_prefix(request);

    request_payout_outputs_success success;
    success.request_id = request.request_id;
    success.flags = exact ? exact_outputs_flag : 0;
    success.coinbase_tx_version = exact ? 2u : 0u;
    success.coinbase_tx_input_sequence = exact ? 0xfffffffeu : 0u;
    success.coinbase_tx_locktime = exact ? static_cast<uint32_t>(height - 1) : 0u;
    success.coinbase_tx_outputs = reserved;
    success.coinbase_prefix = prefix;
    fixture.jds.send(success);
    if (verify) {
        expect_verify_request(fixture, *verify, request);
        verify_payout_outputs_success answer{success.request_id, success.flags,
            success.coinbase_tx_version, success.coinbase_tx_input_sequence,
            success.coinbase_tx_locktime, success.coinbase_tx_outputs, success.coinbase_prefix};
        if (verify_chunked) {
            // Every byte but the last as one 0x07 chunk, the last as the
            // tail. The client rebuilds the outputs however they are split.
            auto const& outputs = success.coinbase_tx_outputs;
            REQUIRE(outputs.size() > 1);
            verify->send(payout_outputs_chunk{success.request_id,
                data_chunk(outputs.begin(), outputs.end() - 1)});
            answer.coinbase_tx_outputs.assign(outputs.end() - 1, outputs.end());
        }
        verify->send(answer);
    }

    declare_mining_job declaration{};
    if (full) {
        declaration = fixture.jds.receive<declare_mining_job>();
        REQUIRE(declaration.request_id == request.request_id);
        REQUIRE(declaration.mining_job_token == data_chunk{1, 2, 3});
        data_chunk raw = declaration.coinbase_tx_prefix;
        data_chunk const pool_prefix(8, 0x12);
        raw.insert(raw.end(), pool_prefix.begin(), pool_prefix.end());
        raw.insert(raw.end(), jd_session::min_extranonce_size, uint8_t{0});
        raw.insert(raw.end(), declaration.coinbase_tx_suffix.begin(),
            declaration.coinbase_tx_suffix.end());
        byte_reader source(raw);
        auto tx = domain::chain::transaction::from_data(source, true);
        REQUIRE(tx);
        REQUIRE(source.is_exhausted());
        REQUIRE(tx->outputs() == paid);
        REQUIRE(tx->version() == (exact ? 2u : 1u));
        REQUIRE(tx->locktime() == success.coinbase_tx_locktime);
        REQUIRE(tx->inputs().size() == 1);
        REQUIRE(tx->inputs().front().sequence() == (exact ? 0xfffffffeu : 0xffffffffu));
        auto const& script = tx->inputs().front().script().bytes();
        REQUIRE(script.size() >= prefix.size());
        REQUIRE(std::equal(prefix.begin(), prefix.end(), script.begin()));
        fixture.jds.send(declare_mining_job_success{declaration.request_id, {9, 8, 7}});
    }
    auto const custom = fixture.pool.receive<set_custom_mining_job>();
    REQUIRE(custom.channel_id == 7);
    REQUIRE(custom.request_id == request.request_id);
    REQUIRE(custom.mining_job_token == (full ? data_chunk{9, 8, 7} : data_chunk{1, 2, 3}));
    REQUIRE(custom.coinbase_prefix == prefix);
    REQUIRE(custom.coinbase_tx_version == (exact ? 2u : 1u));
    REQUIRE(custom.coinbase_tx_input_sequence == (exact ? 0xfffffffeu : 0xffffffffu));
    REQUIRE(custom.coinbase_tx_locktime == success.coinbase_tx_locktime);
    REQUIRE(read_outputs(custom.coinbase_tx_outputs) == paid);
    auto const pooled = miner.next();
    auto const downstream = coinbase_from(pooled);
    REQUIRE(downstream.outputs() == paid);
    REQUIRE(downstream.version() == (exact ? 2u : 1u));
    REQUIRE(downstream.locktime() == success.coinbase_tx_locktime);
    REQUIRE(downstream.inputs().front().sequence() == (exact ? 0xfffffffeu : 0xffffffffu));
    auto const& script = downstream.inputs().front().script().bytes();
    REQUIRE(script.size() >= custom.coinbase_prefix.size());
    REQUIRE(std::equal(custom.coinbase_prefix.begin(), custom.coinbase_prefix.end(), script.begin()));
    if ( ! exact) REQUIRE(downstream.outputs().front().value() != regtest_subsidy);
    return {request, std::move(declaration), custom, pooled};
}

} // namespace

TEST_CASE("sv2 JD client negotiates both modes and consumes either upstream disconnect without reconnecting", "[sv2 jd]") {
    for (bool const full_template : {false, true}) {
        for (bool const pool_drop : {false, true}) {
            CAPTURE(full_template, pool_drop);
            client_fixture fixture;
            auto configuration = settings(fixture.pool, fixture.jds);
            configuration.jd.mode = full_template ? "full-template" : "coinbase-only";
            fixture.start(configuration);
            fixture.setup();
            auto const declaration = fixture.jds.receive<setup_connection>();
            REQUIRE(declaration.protocol == setup_connection::protocol_job_declaration);
            REQUIRE(declaration.flags == (full_template ? 1u : 0u));
            REQUIRE(declaration.endpoint_port == fixture.jds.port);
            fixture.jds.send(setup_connection_success{2, 0});
            answer_extensions(fixture, false, full_template);
            auto const request = fixture.open();
            fixture.accept(request);
            fixture.await(fixture.ready);
            REQUIRE_NOTHROW(fixture.ready.get());
            // An EOF after the one channel request also proves that no second
            // channel request was queued while both upstreams were ready.
            (pool_drop ? fixture.pool : fixture.jds).finish_writing();
            fixture.await(fixture.result);
            REQUIRE_NOTHROW(fixture.result.get());
            fixture.eof(fixture.pool.socket);
            fixture.eof(fixture.jds.socket);

            ::asio::ip::tcp::socket retry(fixture.io);
            auto accepted = std::make_shared<operation>();
            fixture.pool.acceptor.async_accept(retry, [accepted](std::error_code error) {
                accepted->error = error;
                accepted->done = true;
            });
            ::asio::ip::tcp::socket jd_retry(fixture.io);
            auto jd_accepted = std::make_shared<operation>();
            fixture.jds.acceptor.async_accept(jd_retry, [jd_accepted](std::error_code error) {
                jd_accepted->error = error;
                jd_accepted->done = true;
            });
            CHECK_FALSE(fixture.wait_until([&] { return accepted->done; }, 50ms));
            CHECK_FALSE(jd_accepted->done);
        }
    }
}

TEST_CASE("sv2 JD client setup and extended channel refusals terminate both upstreams", "[sv2 jd]") {
    client_fixture fixture;
    fixture.start(settings(fixture.pool, fixture.jds));
    fixture.setup();
    (void)fixture.jds.receive<setup_connection>();
    SECTION("pool setup") {
        fixture.pool.send(setup_connection_error{mining_flag_requires_work_selection, "unsupported-feature-flags"});
        fixture.pool.finish_writing();
    }
    SECTION("JDS setup") {
        fixture.jds.send(setup_connection_error{1, "unsupported-feature-flags"});
        fixture.jds.finish_writing();
    }
    SECTION("pool channel") {
        fixture.jds.send(setup_connection_success{2, 0});
        answer_extensions(fixture, false);
        auto const request = fixture.open();
        fixture.pool.send(open_mining_channel_error{request.request_id, "unknown-user"});
        fixture.pool.finish_writing();
    }
    fixture.finished(false);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
}

TEST_CASE("sv2 JD client stop before run wakes readiness and malformed endpoint or authority construction fails", "[sv2 jd]") {
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    SECTION("stop before run") {
        fixture.client = std::make_shared<jd_client>(configuration, fixture.io.get_executor());
        fixture.ready = ::asio::co_spawn(fixture.io, await_client_ready(fixture.client), ::asio::use_future);
        fixture.client->stop();
        fixture.await(fixture.ready);
        REQUIRE_THROWS_AS(fixture.ready.get(), std::system_error);
        fixture.result = ::asio::co_spawn(fixture.io, run_client(fixture.client), ::asio::use_future);
        fixture.await(fixture.result);
        REQUIRE_NOTHROW(fixture.result.get());
    }
    SECTION("pool endpoint") {
        configuration.jd.mining_address = "invalid";
        REQUIRE_THROWS_AS(jd_client(configuration, fixture.io.get_executor()), std::invalid_argument);
    }
    SECTION("JDS endpoint") {
        configuration.jd.jds_address = "invalid";
        REQUIRE_THROWS_AS(jd_client(configuration, fixture.io.get_executor()), std::invalid_argument);
    }
    SECTION("pool authority") {
        configuration.jd.mining_authority_public_key = "invalid";
        REQUIRE_THROWS_AS(jd_client(configuration, fixture.io.get_executor()), std::invalid_argument);
    }
    SECTION("JDS authority") {
        configuration.jd.jds_authority_public_key = "invalid";
        REQUIRE_THROWS_AS(jd_client(configuration, fixture.io.get_executor()), std::invalid_argument);
    }
}

TEST_CASE("sv2 JD silent setup or channel closes both upstreams while solo jobs keep their payout", "[sv2 jd]") {
    enum class silence { pool_setup, jds_setup, pool_channel };
    auto stage = silence::pool_setup;
    SECTION("pool setup") {}
    SECTION("JDS setup") { stage = silence::jds_setup; }
    SECTION("pool channel") { stage = silence::pool_channel; }
    auto chain = std::make_shared<test::chain_fixture>("sv2_jd_solo", 0);
    client_fixture fixture;
    REQUIRE(chain->created());
    REQUIRE(chain->start());
    auto const block = test::mine_block(domain::chain::block::genesis_regtest().hash(), 1,
        uint32_t(zulu_time()) - test::block_spacing, 0, {}, 0);
    std::vector<domain::chain::block> const blocks{block};
    REQUIRE(chain->organizer().add_headers(test::headers_of(blocks)).headers_added == 1);
    test::persist_headers(*chain, blocks, 1);
    test::connect_bodies(*chain, blocks, 1);
    auto const configuration = settings(fixture.pool, fixture.jds);
    auto provider = std::make_shared<template_provider>(configuration, fixture.io.get_executor(),
        chain->chain(), fixture.work_changes.subscribe(), std::nullopt, provider_clock(),
        ::asio::any_io_executor{}, domain::config::network::regtest);
    fixture.run_work_changes(chain->chain());
    auto result = ::asio::co_spawn(fixture.io, run_provider(provider, chain), ::asio::use_future);
    auto listening = ::asio::co_spawn(fixture.io, provider->wait_until_listening(), ::asio::use_future);
    struct stop_provider {
        io_driver& driver;
        std::shared_ptr<template_provider> provider;
        std::future<void>& result;
        ~stop_provider() {
            provider->stop();
            if (result.valid()) {
                (void)driver.wait_until([&] { return result.wait_for(0s) == std::future_status::ready; }, 1s);
            }
        }
    } cleanup{fixture, provider, result};
    fixture.await(listening);
    auto const port = listening.get();
    REQUIRE(port != 0);
    fixture.pool.handshake();
    fixture.jds.handshake();
    (void)fixture.pool.receive<setup_connection>();
    (void)fixture.jds.receive<setup_connection>();
    if (stage != silence::jds_setup) {
        fixture.jds.send(setup_connection_success{2, 0});
        // Leave RequestExtensions unanswered. This client declares full
        // templates, so that silence ends both upstreams rather than opening
        // a JDS connection without 0x4C54, whichever deadline fires first.
        // The check after both sockets close requires that no replacement
        // stays up.
        auto const extensions = fixture.jds.receive<request_extensions>();
        REQUIRE(extensions.requested_extensions == requested_extensions(true));
    }
    if (stage != silence::pool_setup) {
        auto const request = fixture.open();
        if (stage != silence::pool_channel) fixture.accept(request);
    }
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    auto const pool_closed = fixture.begin_read(fixture.pool.socket, 1);
    auto const jds_closed = fixture.begin_read(fixture.jds.socket, 1);
    // The first work is served while a request is still unanswered, and another
    // miner gets the same solo payout after the pair's deadline has fired.
    solo_job(fixture, port, payout->script);
    REQUIRE_FALSE(pool_closed->done);
    REQUIRE_FALSE(jds_closed->done);
    REQUIRE(fixture.wait_until([&] { return pool_closed->done && jds_closed->done; }));
    REQUIRE(pool_closed->size == 0);
    REQUIRE(pool_closed->error == ::asio::error::eof);
    REQUIRE(jds_closed->size == 0);
    REQUIRE(jds_closed->error == ::asio::error::eof);
    // The client has stopped. Either no second JDS connection was opened, or
    // the negotiation deadline opened one and the pool deadline already closed
    // it. Handshake bytes may already be buffered; the socket must not stay up.
    // Which of the two deadlines fired first does not change this.
    ::asio::ip::tcp::socket replacement(fixture.io);
    auto accepted = std::make_shared<operation>();
    fixture.jds.acceptor.async_accept(replacement, [accepted](std::error_code error) {
        accepted->error = error;
        accepted->done = true;
    });
    if ( ! fixture.wait_until([&] { return accepted->done; }, 50ms)) {
        fixture.jds.acceptor.cancel();
        REQUIRE(fixture.wait_until([&] { return accepted->done; }));
    }
    // An accept error means the reconnect is already gone. A socket that did
    // arrive, including one with a handshake already buffered, must end.
    if (accepted->done && ! accepted->error) {
        auto const end = std::chrono::steady_clock::now() + 1s;
        bool ended = false;
        while ( ! ended && std::chrono::steady_clock::now() < end) {
            auto const chunk = fixture.begin_read(replacement, 64, false);
            if ( ! fixture.wait_until([&] { return chunk->done; }, 200ms)) break;
            if (chunk->error) ended = true;
        }
        REQUIRE(ended);
    }
    solo_job(fixture, port, payout->script);
    provider->stop();
    fixture.await(result);
    REQUIRE_NOTHROW(result.get());
}

TEST_CASE("sv2 JD invalid listener configuration reports failure before accepting upstreams", "[sv2 jd]") {
    auto chain = std::make_shared<test::chain_fixture>("sv2_jd_listener", 0);
    client_fixture fixture;
    REQUIRE(chain->created());
    REQUIRE(chain->start());
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.jds_address.clear();
    auto provider = std::make_shared<template_provider>(configuration, fixture.io.get_executor(),
        chain->chain(), fixture.work_changes.subscribe(), std::nullopt, provider_clock(),
        ::asio::any_io_executor{}, domain::config::network::regtest);
    fixture.run_work_changes(chain->chain());
    auto result = ::asio::co_spawn(fixture.io, run_provider(provider, chain), ::asio::use_future);
    auto listening = ::asio::co_spawn(fixture.io, provider->wait_until_listening(), ::asio::use_future);
    fixture.await(listening);
    REQUIRE_THROWS_AS(listening.get(), std::system_error);
    fixture.await(result);
    REQUIRE_NOTHROW(result.get());
    CHECK_FALSE(fixture.pool.accepted->done);
    CHECK_FALSE(fixture.jds.accepted->done);
}

TEST_CASE("sv2 JD provider stop joins publication waiters and both upstreams", "[sv2 jd]") {
    bool disconnected = false;
    SECTION("allocation is unanswered") {}
    SECTION("upstreams have already ended") { disconnected = true; }
    auto chain = started_chain("sv2_jd_stop");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    REQUIRE(allocation.request_id != 0);
    if (disconnected) {
        fixture.pool.finish_writing();
        fixture.eof(fixture.pool.socket);
        fixture.eof(fixture.jds.socket);
    }

    // Keep the downstream open: stop must end the publication wait itself.
    provider.provider->stop();
    fixture.await(provider.result);
    REQUIRE_NOTHROW(provider.result.get());
    fixture.eof(miner.socket);
    if ( ! disconnected) {
        fixture.eof(fixture.pool.socket);
        fixture.eof(fixture.jds.socket);
    }
}

TEST_CASE("sv2 JD publications wake every subscriber and coalesce to the latest payout", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_publications");
    client_fixture fixture;
    fixture.start(settings(fixture.pool, fixture.jds), &chain->chain());
    auto first = fixture.client->subscribe_publications();
    auto slow = fixture.client->subscribe_publications();
    auto removed = fixture.client->subscribe_publications();
    for (auto const& channel : {first, slow, removed}) {
        auto initial = ::asio::co_spawn(fixture.io, receive_publication(channel), ::asio::use_future);
        fixture.await(initial);
        REQUIRE_NOTHROW(initial.get());
    }
    REQUIRE_FALSE(fixture.client->notice());
    fixture.client->unsubscribe_publications(removed);
    auto removed_wait = ::asio::co_spawn(fixture.io, receive_publication(removed), ::asio::use_future);
    fixture.await(removed_wait);
    REQUIRE_THROWS_AS(removed_wait.get(), std::system_error);
    auto pool_wait = ::asio::co_spawn(fixture.io, receive_publication(first), ::asio::use_future);

    fixture.setup();
    (void)fixture.jds.receive<setup_connection>();
    fixture.jds.send(setup_connection_success{2, 0});
    answer_extensions(fixture, false);
    auto const request = fixture.open();
    fixture.accept(request);
    fixture.await(fixture.ready);
    REQUIRE_NOTHROW(fixture.ready.get());
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, output_bytes(pool_output_list())});
    (void)fixture.jds.receive<declare_mining_job>();
    fixture.await(pool_wait);
    REQUIRE_NOTHROW(pool_wait.get());
    auto const pooled = fixture.client->notice();
    REQUIRE(pooled);
    REQUIRE(pooled->pool);

    // A subscription made after publication has a buffered wake as well.
    auto late = fixture.client->subscribe_publications();
    auto late_initial = ::asio::co_spawn(fixture.io, receive_publication(late), ::asio::use_future);
    fixture.await(late_initial);
    REQUIRE_NOTHROW(late_initial.get());
    REQUIRE(fixture.client->notice()->generation == pooled->generation);
    auto first_fallback = ::asio::co_spawn(fixture.io, receive_publication(first), ::asio::use_future);
    auto late_fallback = ::asio::co_spawn(fixture.io, receive_publication(late), ::asio::use_future);
    fixture.client->stop();
    fixture.await(fixture.result);
    REQUIRE_NOTHROW(fixture.result.get());
    for (auto* result : {&first_fallback, &late_fallback}) {
        fixture.await(*result);
        REQUIRE_NOTHROW(result->get());
    }
    auto const solo = fixture.client->notice();
    REQUIRE(solo);
    REQUIRE_FALSE(solo->pool);
    REQUIRE(solo->generation > pooled->generation);

    // This reader did not drain the pool wake. One buffered wake still leads
    // to the newer solo publication, without retaining a queue of old work.
    auto latest = ::asio::co_spawn(fixture.io, receive_publication(slow), ::asio::use_future);
    fixture.await(latest);
    REQUIRE_NOTHROW(latest.get());
    REQUIRE(fixture.client->notice()->generation == solo->generation);
    auto quiet = ::asio::co_spawn(fixture.io, receive_publication(slow), ::asio::use_future);
    CHECK_FALSE(fixture.wait_until([&] {
        return quiet.wait_for(0s) == std::future_status::ready;
    }, 50ms));
    auto remained_closed = ::asio::co_spawn(fixture.io, receive_publication(removed), ::asio::use_future);
    fixture.await(remained_closed);
    REQUIRE_THROWS_AS(remained_closed.get(), std::system_error);
    slow->cancel();
    slow->close();
    fixture.client->unsubscribe_publications(first);
    fixture.client->unsubscribe_publications(slow);
    fixture.client->unsubscribe_publications(late);
    fixture.await(quiet);
    REQUIRE_THROWS_AS(quiet.get(), std::system_error);
}

TEST_CASE("sv2 JD fallback finishes before a later tip and chain shutdown", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_fallback_tip_stop");
    client_fixture fixture;
    fixture.start(settings(fixture.pool, fixture.jds), &chain->chain());
    handshake_upstreams(fixture, true);
    fixture.await(fixture.ready);
    REQUIRE_NOTHROW(fixture.ready.get());
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, output_bytes(pool_output_list())});
    auto const declaration = fixture.jds.receive<declare_mining_job>();
    auto const pooled = fixture.client->notice();
    REQUIRE(pooled);
    REQUIRE(pooled->pool);

    fixture.jds.send(declare_mining_job_error{declaration.request_id, "policy-refused", {}});
    fixture.jds.finish_writing();
    REQUIRE(fixture.wait_until([&] {
        return fixture.result.wait_for(0s) == std::future_status::ready;
    }, 1s));
    REQUIRE_NOTHROW(fixture.result.get());
    auto const solo = fixture.client->notice();
    REQUIRE(solo);
    REQUIRE_FALSE(solo->pool);
    REQUIRE(solo->generation > pooled->generation);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);

    // Connecting a successor publishes a real tip after the JD attempt ended.
    // It must not revive declarations or replace the terminal solo notice.
    auto const block = test::mine_block(solo->previous, 2, uint32_t(zulu_time()), 0, {}, 0);
    std::vector<domain::chain::block> const blocks{block};
    REQUIRE(chain->organizer().add_headers(test::headers_of(blocks)).headers_added == 1);
    test::persist_headers(*chain, blocks, 2);
    test::connect_bodies(*chain, blocks, 2);
    auto const view = chain->chain().chain_view();
    REQUIRE(view);
    REQUIRE(view->tip_hash == block.hash());
    CHECK_FALSE(fixture.wait_until([&] { return fixture.client->notice() != solo; }, 50ms));

    // run() has joined its watch of the work bell, so a later ring and chain
    // shutdown can outlive the client.
    std::weak_ptr<jd_client> const ended = fixture.client;
    fixture.client.reset();
    REQUIRE(ended.expired());
    REQUIRE(chain->chain().stop());
    fixture.io.restart();
    fixture.io.run_for(50ms);
}

TEST_CASE("sv2 JD invalid configuration refuses full node startup before opening the chain", "[sv2 jd]") {
    client_fixture fixture;
    test::chain_fixture directory{"sv2_jd_startup"};
    REQUIRE(directory.created());
    node::configuration config(domain::config::network::regtest);
    config.database.directory = directory.dir();
    config.network.threads = 1;
    config.network.inbound_port = 0;
    config.network.inbound_connections = 0;
    config.network.outbound_connections = 0;
    config.network.hosts_file = directory.dir() / "hosts.dat";
    config.network.banlist_file = directory.dir() / "banlist.dat";
    config.network.peers_file = directory.dir() / "peers.dat";
    config.sv2 = settings(fixture.pool, fixture.jds);
    SECTION("listener disabled") { config.sv2.enabled = false; }
    SECTION("mining disabled") { config.sv2.mining.enabled = false; }
    SECTION("missing JDS") { config.sv2.jd.jds_address.clear(); }
    SECTION("missing mode") { config.sv2.jd.mode.clear(); }
    SECTION("invalid key") { config.sv2.jd.mining_authority_public_key = "invalid"; }
    SECTION("missing solo payout") { config.sv2.mining.address.clear(); }
    node::full_node full_node(config);
    auto result = ::asio::co_spawn(fixture.io, full_node.start(), ::asio::use_future);
    fixture.await(result);
    REQUIRE(result.get() == error::operation_failed);
    REQUIRE(full_node.stopped());
    REQUIRE(full_node.chain().stopped());
    CHECK_FALSE(fixture.pool.accepted->done);
    CHECK_FALSE(fixture.jds.accepted->done);
}

TEST_CASE("sv2 JD declares the local template in both modes and pays the pool output", "[sv2 jd]") {
    bool full = true;
    SECTION("full-template") {}
    SECTION("coinbase-only") { full = false; }
    auto chain = started_chain(full ? "sv2_jd_decl_full" : "sv2_jd_decl_coin");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = full ? "full-template" : "coinbase-only";
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, full);
    // The token is outstanding while this miner reads. Solo work must already
    // be being served; the allocation does not gate the job.
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), payout->script, 1));
    auto const tip = chain->chain().chain_view();
    REQUIRE(tip);
    REQUIRE(miner.work.prev.prev_hash == tip->tip_hash);
    auto const declared = declare_local_template(fixture, miner, full);
    REQUIRE(declared.pooled.prev.prev_hash == miner.work.prev.prev_hash);
    REQUIRE(declared.pooled.job.merkle_path == miner.work.job.merkle_path);
    REQUIRE(declared.custom.prev_hash == tip->tip_hash);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    auto quiet = fixture.begin_read(fixture.pool.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD forwards a share that meets the upstream target and connects a network solution", "[sv2 jd]") {
    enum class kind { forward, below, block };
    auto mode = kind::forward;
    SECTION("above upstream target") {}
    SECTION("below upstream target") { mode = kind::below; }
    SECTION("network target") { mode = kind::block; }
    char const* tag = "sv2_jd_forward";
    if (mode == kind::below) tag = "sv2_jd_below";
    if (mode == kind::block) tag = "sv2_jd_block";
    auto chain = started_chain(tag, mode == kind::block);
    client_fixture fixture;
    std::optional<submission_pipeline> pipeline;
    if (mode == kind::block) pipeline.emplace(fixture, *chain);
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    hash_digest tiny{};
    tiny[0] = 1;
    handshake_upstreams(fixture, true, mode == kind::below ? &tiny : nullptr);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    constexpr uint32_t custom_job_id = 77;
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, custom_job_id});
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, mode == kind::block);
    submit_shares_extended const submission{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce};
    if (mode == kind::below) {
        REQUIRE(to_uint256(share_hash(declared.pooled, extranonce, nonce)) > to_uint256(tiny));
        auto pool_quiet = fixture.begin_read(fixture.pool.socket, 1);
        auto jds_quiet = fixture.begin_read(fixture.jds.socket, 1);
        fixture.write(miner.socket, frame(submission));
        auto const accepted = receive_plain<submit_shares_success>(fixture, miner.socket);
        REQUIRE(accepted.channel_id == miner.opened.channel_id);
        REQUIRE(accepted.last_sequence_number == 1);
        CHECK_FALSE(fixture.wait_until([&] {
            return pool_quiet->done || jds_quiet->done;
        }, 500ms));
        return;
    }
    fixture.write(miner.socket, frame(submission));
    std::optional<push_solution> pushed;
    if (mode == kind::block) pushed = fixture.jds.receive<push_solution>();
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == custom_job_id);
    REQUIRE(forwarded.nonce == nonce);
    REQUIRE(forwarded.ntime == declared.pooled.prev.ntime_start);
    REQUIRE(forwarded.version == declared.pooled.job.version);
    data_chunk full = declared.pooled.prefix;
    full.insert(full.end(), extranonce.begin(), extranonce.end());
    // The pool's 8-byte prefix and its whole grant.
    REQUIRE(full.size() == 8 + jd_session::min_extranonce_size);
    REQUIRE(forwarded.extranonce == data_chunk(full.begin() + 8, full.end()));
    if (pushed) {
        REQUIRE(pushed->extranonce == full);
        REQUIRE(pushed->prev_hash == declared.pooled.prev.prev_hash);
        REQUIRE(pushed->nonce == nonce);
        REQUIRE(pushed->ntime == declared.pooled.prev.ntime_start);
        REQUIRE(pushed->nbits == declared.pooled.prev.nbits);
        REQUIRE(pushed->version == declared.pooled.job.version);
        auto const solved = share_hash(declared.pooled, extranonce, nonce);
        REQUIRE(fixture.wait_until([&] {
            auto const view = chain->chain().chain_view();
            return view && view->connected_tip_height == 2 && view->tip_hash == solved;
        }, 10s));
        auto const next = fixture.jds.receive<allocate_mining_job_token>();
        REQUIRE(next.request_id != declared.custom.request_id);
        REQUIRE(next.user_identifier == "account.worker");
        return;
    }
    fixture.pool.send(submit_shares_success{forwarded.channel_id,
        forwarded.sequence_number, 1, 1});
    auto quiet = fixture.begin_read(fixture.pool.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD fallback pays the solo address on the next downstream job", "[sv2 jd]") {
    enum class trigger { allocate, declare_error, custom_error, share_error, pool_drop, jds_drop };
    auto which = trigger::allocate;
    SECTION("allocation timeout") {}
    SECTION("declaration error") { which = trigger::declare_error; }
    SECTION("custom job error") { which = trigger::custom_error; }
    SECTION("share error") { which = trigger::share_error; }
    SECTION("pool drop") { which = trigger::pool_drop; }
    SECTION("jds drop") { which = trigger::jds_drop; }
    bool const full = which != trigger::custom_error;
    char const* tag = "sv2_jd_fall_alloc";
    if (which == trigger::declare_error) tag = "sv2_jd_fall_declare";
    if (which == trigger::custom_error) tag = "sv2_jd_fall_custom";
    if (which == trigger::share_error) tag = "sv2_jd_fall_share";
    if (which == trigger::pool_drop) tag = "sv2_jd_fall_pool";
    if (which == trigger::jds_drop) tag = "sv2_jd_fall_jds";
    auto chain = started_chain(tag);
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = full ? "full-template" : "coinbase-only";
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, full);
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), payout->script, 1));
    if (which == trigger::allocate) {
        // The JDS has the token request and does not answer it. The 3 second
        // declaration deadline closes both upstreams. The miner already on
        // solo work is not given another job, and a new miner is still paid
        // sv2.mining.address.
        auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
        REQUIRE(allocation.user_identifier == "account.worker");
        auto pool_closed = fixture.begin_read(fixture.pool.socket, 1);
        auto jds_closed = fixture.begin_read(fixture.jds.socket, 1);
        auto pending = fixture.begin_read(miner.socket, 1);
        REQUIRE(fixture.wait_until([&] { return pool_closed->done && jds_closed->done; }));
        REQUIRE(pool_closed->size == 0);
        REQUIRE(pool_closed->error == ::asio::error::eof);
        REQUIRE(jds_closed->size == 0);
        REQUIRE(jds_closed->error == ::asio::error::eof);
        CHECK_FALSE(pending->done);
        solo_job(fixture, provider.port, payout->script);
        require_no_reconnect(fixture);
        return;
    }
    auto const declared = declare_local_template(fixture, miner, full,
        which != trigger::declare_error);
    REQUIRE(declared.pooled.prev.prev_hash == miner.work.prev.prev_hash);
    REQUIRE(declared.pooled.job.merkle_path == miner.work.job.merkle_path);
    if (which == trigger::declare_error) {
        fixture.jds.send(declare_mining_job_error{declared.declaration.request_id,
            "unknown-pool-policy", {}});
    } else if (which == trigger::custom_error) {
        fixture.pool.send(set_custom_mining_job_error{declared.custom.channel_id,
            declared.custom.request_id, "policy-refused"});
    } else if (which == trigger::share_error) {
        fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
            declared.custom.request_id, 77});
        data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
        auto const nonce = find_nonce(declared.pooled, extranonce, false);
        fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
            declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
            declared.pooled.job.version, extranonce}));
        auto const forwarded = fixture.pool.receive<submit_shares_extended>();
        REQUIRE(forwarded.job_id == 77);
        fixture.pool.send(submit_shares_error{forwarded.channel_id,
            forwarded.sequence_number, "invalid-share"});
    } else {
        fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
            declared.custom.request_id, 77});
        (which == trigger::pool_drop ? fixture.pool : fixture.jds).finish_writing();
    }
    require_solo_again(miner, declared.pooled, payout->script);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD granted payout outputs are what downstream miners and the pool see", "[sv2 jd]") {
    bool full = true;
    bool exact = true;
    SECTION("full-template exact outputs") {}
    SECTION("coinbase-only exact outputs") { full = false; }
    SECTION("full-template without the exact flag") { exact = false; }
    char const* tag = "sv2_jd_pay_exact";
    if ( ! full) tag = "sv2_jd_pay_coin";
    if ( ! exact) tag = "sv2_jd_pay_split";
    auto chain = started_chain(tag);
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = full ? "full-template" : "coinbase-only";
    std::string error;
    auto const solo = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(solo);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, full, nullptr, true);
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), solo->script, 1));
    auto const tip = chain->chain().chain_view();
    REQUIRE(tip);
    auto const round = complete_payout(fixture, miner, full, exact, tip->connected_tip_height + 1);
    fixture.pool.send(set_custom_mining_job_success{round.custom.channel_id,
        round.custom.request_id, 77});
    auto quiet = fixture.begin_read(fixture.pool.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD extension silence closes that JDS connection and asks for a base token on the next one", "[sv2 jd]") {
    // Coinbase-only: 0x4C54 is optional there, so a connection without
    // extensions may take over.
    auto chain = started_chain("sv2_jd_ext_quiet");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = "coinbase-only";
    provider_run provider(fixture, configuration, chain);
    fixture.pool.handshake();
    fixture.jds.handshake();
    (void)fixture.pool.receive<setup_connection>();
    (void)fixture.jds.receive<setup_connection>();
    fixture.jds.send(setup_connection_success{2, 0});
    auto const extensions = fixture.jds.receive<request_extensions>();
    REQUIRE(extensions.request_id == 1);
    REQUIRE(extensions.requested_extensions == requested_extensions(false));
    auto const began = std::chrono::steady_clock::now();
    auto const channel = fixture.open();
    fixture.accept(channel);
    // Armed before the close. A pool frame, or the pool socket dropping, is
    // the replacement taking the mining connection with it.
    auto pool_quiet = fixture.begin_read(fixture.pool.socket, 1);
    ::asio::ip::tcp::socket again(fixture.io);
    auto accepted = std::make_shared<operation>();
    fixture.jds.acceptor.async_accept(again, [accepted](std::error_code error) {
        accepted->error = error;
        accepted->done = true;
    });
    // The socket that received RequestExtensions carries no token. The close
    // is the response deadline, so it is not immediate.
    fixture.eof(fixture.jds.socket);
    REQUIRE(std::chrono::steady_clock::now() - began >= 1s);
    REQUIRE_FALSE(pool_quiet->done);
    REQUIRE(fixture.wait_until([&] { return accepted->done; }));
    REQUIRE_FALSE(accepted->error);
    auto transport = handshake_responder(fixture, again, fixture.jds.authority);
    auto const setup = receive_encrypted<setup_connection>(fixture, again, transport);
    REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
    REQUIRE(setup.flags == 0u);
    REQUIRE(setup.endpoint_host == "127.0.0.1");
    REQUIRE(setup.endpoint_port == fixture.jds.port);
    send_encrypted(fixture, again, transport, frame(setup_connection_success{2, 0}));
    // SetupConnection.Success is not followed by RequestExtensions. decode
    // rejects that type; the next frame is the base-token request.
    auto const allocation = receive_encrypted<allocate_mining_job_token>(fixture, again, transport);
    REQUIRE(allocation.user_identifier == "account.worker");
    REQUIRE(allocation.request_id != 0);
    CHECK_FALSE(fixture.wait_until([&] { return pool_quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD full-template stops on a JDS without BCH large templates and opens no other connection", "[sv2 jd]") {
    // CHIP-2026-12 Serving Bitcoin Cash rule 4: an answer without 0x4C54, a
    // refusal or silence ends the attempt. No connection without it follows.
    int answer = 0;
    SECTION("granted without 0x4C54") {}
    SECTION("refused") { answer = 1; }
    SECTION("silent") { answer = 2; }
    client_fixture fixture;
    fixture.start(settings(fixture.pool, fixture.jds));
    fixture.setup();
    auto const setup = fixture.jds.receive<setup_connection>();
    REQUIRE(setup.flags == 1u);
    fixture.jds.send(setup_connection_success{2, 0});
    auto const extensions = fixture.jds.receive<request_extensions>();
    REQUIRE(extensions.requested_extensions == requested_extensions(true));
    // The pool is ready, so the JDS answer, or its silence, decides.
    auto const request = fixture.open();
    fixture.accept(request);
    ::asio::ip::tcp::socket again(fixture.io);
    auto accepted = std::make_shared<operation>();
    fixture.jds.acceptor.async_accept(again, [accepted](std::error_code error) {
        accepted->error = error;
        accepted->done = true;
    });
    if (answer == 0) {
        fixture.jds.send(request_extensions_success{extensions.request_id,
            {requested_payout_outputs_extension}});
    } else if (answer == 1) {
        fixture.jds.send(request_extensions_error{extensions.request_id, {large_templates_extension}, {}});
    }
    fixture.await(fixture.ready);
    REQUIRE_THROWS_AS(fixture.ready.get(), std::system_error);
    fixture.await(fixture.result);
    REQUIRE_NOTHROW(fixture.result.get());
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    CHECK_FALSE(fixture.wait_until([&] { return accepted->done; }, 300ms));
    fixture.jds.acceptor.cancel();
    REQUIRE(fixture.wait_until([&] { return accepted->done; }));
    REQUIRE(accepted->error);
}

TEST_CASE("sv2 JD sets a new JDS connection up in full-template after a coinbase-only refusal", "[sv2 jd]") {
    bool large = true;
    SECTION("the new connection grants 0x4C54") {}
    SECTION("the new connection refuses 0x4C54") { large = false; }
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = "coinbase-only";
    fixture.start(configuration);
    fixture.setup();
    auto const first = fixture.jds.receive<setup_connection>();
    REQUIRE(first.flags == 0u);
    ::asio::ip::tcp::socket again(fixture.io);
    auto accepted = std::make_shared<operation>();
    fixture.jds.acceptor.async_accept(again, [accepted](std::error_code error) {
        accepted->error = error;
        accepted->done = true;
    });
    // CHIP-2026-12 Refusal and Fallback. The refused socket is closed and
    // never set up a second time.
    fixture.jds.send(setup_connection_error{1, "unsupported-feature-flags"});
    fixture.eof(fixture.jds.socket);
    REQUIRE(fixture.wait_until([&] { return accepted->done; }));
    REQUIRE_FALSE(accepted->error);
    auto transport = handshake_responder(fixture, again, fixture.jds.authority);
    auto const setup = receive_encrypted<setup_connection>(fixture, again, transport);
    REQUIRE(setup.protocol == setup_connection::protocol_job_declaration);
    REQUIRE(setup.flags == 1u);
    REQUIRE(setup.endpoint_port == fixture.jds.port);
    send_encrypted(fixture, again, transport, frame(setup_connection_success{2, 0}));
    auto const extensions = receive_encrypted<request_extensions>(fixture, again, transport);
    REQUIRE(extensions.requested_extensions == requested_extensions(true));
    // The pool connection stayed up through the replacement.
    auto const request = fixture.open();
    fixture.accept(request);
    if ( ! large) {
        // Full-template from here on, so 0x4C54 is required (CHIP-2026-12
        // Serving Bitcoin Cash rule 4): both upstreams close.
        send_encrypted(fixture, again, transport, frame(request_extensions_error{extensions.request_id,
            {large_templates_extension}, {}}));
        fixture.await(fixture.ready);
        REQUIRE_THROWS_AS(fixture.ready.get(), std::system_error);
        fixture.await(fixture.result);
        REQUIRE_NOTHROW(fixture.result.get());
        fixture.eof(fixture.pool.socket);
        return;
    }
    send_encrypted(fixture, again, transport, frame(request_extensions_success{extensions.request_id,
        {large_templates_extension}}));
    fixture.await(fixture.ready);
    REQUIRE_NOTHROW(fixture.ready.get());
    fixture.pool.finish_writing();
    fixture.await(fixture.result);
    REQUIRE_NOTHROW(fixture.result.get());
    fixture.eof(fixture.pool.socket);
}

TEST_CASE("sv2 JD closes both upstreams on a JDS frame of an extension it did not grant", "[sv2 jd]") {
    // CHIP-2026-12 handshake rule 5. Payout and large template frames go to
    // the declaration without the session, so the client checks them first.
    // Coinbase-only, where a JDS may grant neither.
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = "coinbase-only";
    fixture.start(configuration);
    fixture.setup();
    (void)fixture.jds.receive<setup_connection>();
    fixture.jds.send(setup_connection_success{2, 0});
    answer_extensions(fixture, false, false);
    auto const request = fixture.open();
    fixture.accept(request);
    fixture.await(fixture.ready);
    REQUIRE_NOTHROW(fixture.ready.get());
    SECTION("Requested Payout Outputs") {
        fixture.jds.send(payout_outputs_stale{});
    }
    SECTION("BCH large templates") {
        fixture.jds.send(allocate_mining_job_token_coinbase_outputs{1, {1}});
    }
    fixture.await(fixture.result);
    REQUIRE_NOTHROW(fixture.result.get());
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
}

TEST_CASE("sv2 JD stale payout notice allocates a new token before declaring", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_pay_stale");
    client_fixture fixture;
    provider_run provider(fixture, settings(fixture.pool, fixture.jds), chain);
    handshake_upstreams(fixture, true, nullptr, true);
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    auto const reserved = output_bytes(paid_split(false));
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, reserved});
    auto const request = fixture.jds.receive<request_payout_outputs>();
    REQUIRE(request.request_id == allocation.request_id);
    REQUIRE(request.mining_job_token == data_chunk{1, 2, 3});
    auto const prefix = answered_prefix(request);
    fixture.jds.send(payout_outputs_stale{});
    request_payout_outputs_success success;
    success.request_id = request.request_id;
    success.flags = exact_outputs_flag;
    success.coinbase_tx_version = 2;
    success.coinbase_tx_input_sequence = 0xfffffffeu;
    success.coinbase_tx_locktime = request.height == 0 ? 0 : request.height - 1;
    success.coinbase_tx_outputs = reserved;
    success.coinbase_prefix = prefix;
    fixture.jds.send(success);
    auto const again = fixture.jds.receive<allocate_mining_job_token>();
    REQUIRE(again.request_id == request.request_id + 1);
    REQUIRE(again.user_identifier == allocation.user_identifier);
    auto quiet = fixture.begin_read(fixture.jds.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 200ms));
}

TEST_CASE("sv2 JD payout error and timeout fall back without replacing the solo job", "[sv2 jd]") {
    bool timeout = false;
    SECTION("error") {}
    SECTION("timeout") { timeout = true; }
    auto chain = started_chain(timeout ? "sv2_jd_pay_time" : "sv2_jd_pay_err");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const solo = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(solo);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true, nullptr, true);
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), solo->script, 1));
    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    auto const reserved = output_bytes(paid_split(false));
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, reserved});
    auto const request = fixture.jds.receive<request_payout_outputs>();
    REQUIRE(request.request_id == allocation.request_id);
    if ( ! timeout) {
        fixture.jds.send(request_payout_outputs_error{request.request_id,
            "payout-outputs-unavailable"});
    }
    auto pool_closed = fixture.begin_read(fixture.pool.socket, 1);
    auto jds_closed = fixture.begin_read(fixture.jds.socket, 1);
    auto pending = fixture.begin_read(miner.socket, 1);
    if (timeout) CHECK_FALSE(fixture.wait_until([&] { return pool_closed->done; }, 500ms));
    REQUIRE(fixture.wait_until([&] { return pool_closed->done && jds_closed->done; }));
    REQUIRE(pool_closed->size == 0);
    REQUIRE(pool_closed->error == ::asio::error::eof);
    REQUIRE(jds_closed->size == 0);
    REQUIRE(jds_closed->error == ::asio::error::eof);
    CHECK_FALSE(pending->done);
    solo_job(fixture, provider.port, solo->script);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD stale payout answers keep both upstreams and the pool is asked again", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_pay_repeat");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const solo = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(solo);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true, nullptr, true);
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), solo->script, 1));
    auto const tip = chain->chain().chain_view();
    REQUIRE(tip);

    // The pool's node is on another tip than this one: every request for this
    // tip is answered stale, with no notice. Twice here, which used to end the
    // session. The second wait is twice the first: every request takes one of
    // the pool's tokens.
    auto const reserved = output_bytes(paid_split(false));
    uint32_t previous_id = 0;
    for (int round = 0; round < 2; ++round) {
        CAPTURE(round);
        auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
        if (round != 0) REQUIRE(allocation.request_id == previous_id + 1);
        previous_id = allocation.request_id;
        fixture.jds.send(allocate_mining_job_token_success{allocation.request_id, {1, 2, 3}, reserved});
        auto const request = fixture.jds.receive<request_payout_outputs>();
        REQUIRE(request.request_id == allocation.request_id);
        auto const asked = std::chrono::steady_clock::now();
        fixture.jds.send(request_payout_outputs_error{request.request_id,
            std::string(error_stale_payout_outputs)});

        // Not at once: the answer would be the same. The next token is asked
        // for after the wait, on the same two connections.
        auto const arrived = [&] {
            std::error_code ignored;
            return fixture.jds.socket.available(ignored) > 0;
        };
        CHECK_FALSE(fixture.wait_until(arrived, 400ms));
        REQUIRE(fixture.wait_until(arrived));
        CHECK(std::chrono::steady_clock::now() - asked >= (round == 0 ? 800ms : 1800ms));
    }

    // The pool's node reaches the tip, and the same session declares on it:
    // the third token, the payout outputs, the declaration and the custom job.
    auto const round = complete_payout(fixture, miner, true, true, tip->connected_tip_height + 1);
    REQUIRE(round.request.request_id == previous_id + 1);
    fixture.pool.send(set_custom_mining_job_success{round.custom.channel_id,
        round.custom.request_id, 77});
    auto pool_quiet = fixture.begin_read(fixture.pool.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return pool_quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD declares the tip again when the pool's payouts move under the installed job", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_pay_moved");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true, nullptr, true);
    miner_link miner(fixture, provider.port);
    auto const tip = chain->chain().chain_view();
    REQUIRE(tip);
    auto const first = complete_payout(fixture, miner, true, true, tip->connected_tip_height + 1);
    fixture.pool.send(set_custom_mining_job_success{first.custom.channel_id,
        first.custom.request_id, 77});

    // The pool's share chain moved, twice in a moment. The outputs of job 77
    // are those of a token the pool has left, and the pool counts shares on
    // that job only until enough newer jobs follow it. Two notices inside one
    // spacing are one new declaration, on the same two connections.
    fixture.jds.send(payout_outputs_stale{});
    fixture.jds.send(payout_outputs_stale{});
    auto const arrived = [&] {
        std::error_code ignored;
        return fixture.jds.socket.available(ignored) > 0;
    };
    REQUIRE(fixture.wait_until(arrived, 8s));
    auto const second = complete_payout(fixture, miner, true, true, tip->connected_tip_height + 1);
    REQUIRE(second.request.request_id == first.request.request_id + 1);
    fixture.pool.send(set_custom_mining_job_success{second.custom.channel_id,
        second.custom.request_id, 78});
    CHECK_FALSE(fixture.wait_until(arrived, 300ms));
}

TEST_CASE("sv2 JD declares again when the pool no longer holds the accepted job", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_share_stale");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.job_id == 77);

    // The pool has dropped job 77: its own jobs moved on. The share is lost,
    // neither connection is closed, and the template is declared again.
    captured_log log;
    fixture.pool.send(submit_shares_error{forwarded.channel_id, forwarded.sequence_number,
        "stale-share"});
    auto const arrived = [&] {
        std::error_code ignored;
        return fixture.jds.socket.available(ignored) > 0;
    };
    REQUIRE(fixture.wait_until(arrived, 8s));
    REQUIRE(log.count("Pool no longer holds job 77") >= 1);
    REQUIRE(log.count("pool refused a valid share") == 0);
    auto const again = declare_local_template(fixture, miner, true);
    REQUIRE(again.custom.request_id == declared.custom.request_id + 1);
    fixture.pool.send(set_custom_mining_job_success{again.custom.channel_id,
        again.custom.request_id, 78});
    auto quiet = fixture.begin_read(fixture.pool.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD falls back when the pool answers share after share as stale", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_share_stale_run");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});

    // Eight stale answers in a row are the race with the pool's job stream.
    // The ninth, with no share counted in between, is a pool that does not
    // count valid work, and ends the session as any refused share does.
    captured_log log;
    for (uint8_t round = 0; round < 9; ++round) {
        CAPTURE(round);
        data_chunk const extranonce(miner.opened.extranonce_size, uint8_t(0x60 + round));
        auto const nonce = find_nonce(declared.pooled, extranonce, false);
        fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id,
            uint32_t{round} + 1, declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
            declared.pooled.job.version, extranonce}));
        auto const forwarded = fixture.pool.receive<submit_shares_extended>();
        REQUIRE(forwarded.job_id == 77);
        // The node answers the miner itself. Read each answer, so the frame
        // that follows the last one is the solo job.
        REQUIRE(receive_plain<submit_shares_success>(fixture, miner.socket).last_sequence_number
            == uint32_t{round} + 1);
        fixture.pool.send(submit_shares_error{forwarded.channel_id, forwarded.sequence_number,
            "stale-share"});
    }
    require_solo_again(miner, declared.pooled, payout->script);
    REQUIRE(log.count("pool refused a valid share on an accepted job (stale-share)") >= 1);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD forwards a share for an upstream job id of zero without falling back", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_zero_job");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    // sv2-spec 5.3.19: SetCustomMiningJob.Success.job_id is a U32. Zero is in range.
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 0});
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const local = receive_plain<submit_shares_success>(fixture, miner.socket);
    REQUIRE(local.channel_id == miner.opened.channel_id);
    REQUIRE(local.last_sequence_number == 1);
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 0);
    REQUIRE(forwarded.nonce == nonce);
    REQUIRE(forwarded.ntime == declared.pooled.prev.ntime_start);
    REQUIRE(forwarded.version == declared.pooled.job.version);
    data_chunk full = declared.pooled.prefix;
    full.insert(full.end(), extranonce.begin(), extranonce.end());
    REQUIRE(forwarded.extranonce == data_chunk(full.begin() + 8, full.end()));
    fixture.pool.send(submit_shares_success{forwarded.channel_id,
        forwarded.sequence_number, 1, 1});
    // Job id zero is not a refusal. The pool stays up and the miner is not
    // moved back to the solo coinbase. accept() gave this channel the maximum
    // target, so the share meets it.
    auto pool_quiet = fixture.begin_read(fixture.pool.socket, 1);
    auto miner_quiet = fixture.begin_read(miner.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] {
        return pool_quiet->done || miner_quiet->done;
    }, 300ms));
}

TEST_CASE("sv2 JD does not submit a cached share under a replaced declaration", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_replaced_share");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    // The in-flight declaration has to survive connect_bodies, which is what
    // publishes the tip that replaces it. This test does not wait the deadline out.
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const first = declare_local_template(fixture, miner, true);

    data_chunk const cached_extranonce(miner.opened.extranonce_size, 0x5a);
    auto const cached_nonce = find_nonce(first.pooled, cached_extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        first.pooled.job.job_id, cached_nonce, first.pooled.prev.ntime_start,
        first.pooled.job.version, cached_extranonce}));
    auto const cached_ack = receive_plain<submit_shares_success>(fixture, miner.socket);
    REQUIRE(cached_ack.channel_id == miner.opened.channel_id);
    REQUIRE(cached_ack.last_sequence_number == 1);
    // Accepted downstream, withheld upstream until SetCustomMiningJob.Success.
    expect_idle(fixture, fixture.pool.socket);

    auto const block = test::mine_block(first.pooled.prev.prev_hash, 2,
        uint32_t(zulu_time()), 0, {}, 0);
    std::vector<domain::chain::block> const blocks{block};
    REQUIRE(chain->organizer().add_headers(test::headers_of(blocks)).headers_added == 1);
    test::persist_headers(*chain, blocks, 2);
    test::connect_bodies(*chain, blocks, 2);
    auto const view = chain->chain().chain_view();
    REQUIRE(view);
    REQUIRE(view->tip_hash == block.hash());

    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    REQUIRE(allocation.request_id != 0);
    REQUIRE(allocation.request_id != first.custom.request_id);
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, output_bytes(pool_output_list())});
    auto const declaration = fixture.jds.receive<declare_mining_job>();
    REQUIRE(declaration.request_id == allocation.request_id);
    fixture.jds.send(provide_missing_transactions{declaration.request_id, {}});
    auto const supplied = fixture.jds.receive<provide_missing_transactions_success>();
    REQUIRE(supplied.request_id == declaration.request_id);
    REQUIRE(supplied.transaction_list.empty());
    fixture.jds.send(declare_mining_job_success{declaration.request_id, {9, 8, 7}});
    auto const custom = fixture.pool.receive<set_custom_mining_job>();
    REQUIRE(custom.channel_id == 7);
    REQUIRE(custom.request_id == allocation.request_id);
    REQUIRE(custom.prev_hash == block.hash());

    // The tip can publish a solo job before the new pool coinbase. Take the
    // job that pays the pool on this block.
    std::optional<downstream_work> accepted_work;
    for (int attempt = 0; attempt < 3 && ! accepted_work; ++attempt) {
        auto const job = miner.next();
        if (pays(coinbase_from(job), pool_script(), 2) && job.prev.prev_hash == block.hash()) {
            accepted_work = job;
        }
    }
    REQUIRE(accepted_work);

    data_chunk const extranonce(miner.opened.extranonce_size, 0x5b);
    auto const nonce = find_nonce(*accepted_work, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 2,
        accepted_work->job.job_id, nonce, accepted_work->prev.ntime_start,
        accepted_work->job.version, extranonce}));
    auto const local = receive_plain<submit_shares_success>(fixture, miner.socket);
    REQUIRE(local.channel_id == miner.opened.channel_id);
    REQUIRE(local.last_sequence_number == 2);
    expect_idle(fixture, fixture.pool.socket);

    constexpr uint32_t accepted_job_id = 91;
    fixture.pool.send(set_custom_mining_job_success{custom.channel_id,
        custom.request_id, accepted_job_id});
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == accepted_job_id);
    REQUIRE(forwarded.nonce == nonce);
    REQUIRE(forwarded.ntime == accepted_work->prev.ntime_start);
    REQUIRE(forwarded.version == accepted_work->job.version);
    data_chunk full = accepted_work->prefix;
    full.insert(full.end(), extranonce.begin(), extranonce.end());
    // Reconstructs the 0x5b roll from this declaration. The cached share rolled 0x5a.
    REQUIRE(forwarded.extranonce == data_chunk(full.begin() + 8, full.end()));
    // A second frame would be the share mined on the replaced coinbase.
    REQUIRE(fixture.pool.frames.empty());
    fixture.pool.send(submit_shares_success{forwarded.channel_id,
        forwarded.sequence_number, 1, 1});
    auto pool_quiet = fixture.begin_read(fixture.pool.socket, 1);
    auto miner_quiet = fixture.begin_read(miner.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] {
        return pool_quiet->done || miner_quiet->done;
    }, 300ms));
}

TEST_CASE("sv2 JD ignores a share error for a sequence it never sent", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_unknown_share");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});

    captured_log log;
    fixture.pool.send(submit_shares_error{declared.custom.channel_id, 99, "never-sent"});
    REQUIRE(fixture.wait_until([&] {
        return log.count("ignoring share error for unknown sequence 99") >= 1;
    }));
    REQUIRE(log.count("pool refused a valid share") == 0);

    // The pool is still the one paying this job. A later share is forwarded.
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == declared.custom.channel_id);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);
    REQUIRE(forwarded.nonce == nonce);
}

TEST_CASE("sv2 JD ignores a share error for a replaced declaration", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_stale_share_error");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    // The accepted declaration has to survive connect_bodies, which publishes
    // the tip that replaces it. This test does not wait that deadline out.
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const first = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{first.custom.channel_id,
        first.custom.request_id, 77});

    data_chunk const first_extranonce(miner.opened.extranonce_size, 0x5a);
    auto const first_nonce = find_nonce(first.pooled, first_extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        first.pooled.job.job_id, first_nonce, first.pooled.prev.ntime_start,
        first.pooled.job.version, first_extranonce}));
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);
    fixture.pool.send(submit_shares_success{forwarded.channel_id,
        forwarded.sequence_number, 1, 1});

    auto const block = test::mine_block(first.pooled.prev.prev_hash, 2,
        uint32_t(zulu_time()), 0, {}, 0);
    std::vector<domain::chain::block> const blocks{block};
    REQUIRE(chain->organizer().add_headers(test::headers_of(blocks)).headers_added == 1);
    test::persist_headers(*chain, blocks, 2);
    test::connect_bodies(*chain, blocks, 2);
    auto const view = chain->chain().chain_view();
    REQUIRE(view);
    REQUIRE(view->tip_hash == block.hash());

    auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
    REQUIRE(allocation.request_id != first.custom.request_id);
    fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
        {1, 2, 3}, output_bytes(pool_output_list())});
    auto const declaration = fixture.jds.receive<declare_mining_job>();
    REQUIRE(declaration.request_id == allocation.request_id);
    fixture.jds.send(provide_missing_transactions{declaration.request_id, {}});
    auto const supplied = fixture.jds.receive<provide_missing_transactions_success>();
    REQUIRE(supplied.request_id == declaration.request_id);
    REQUIRE(supplied.transaction_list.empty());
    fixture.jds.send(declare_mining_job_success{declaration.request_id, {9, 8, 7}});
    auto const custom = fixture.pool.receive<set_custom_mining_job>();
    REQUIRE(custom.channel_id == 7);
    REQUIRE(custom.request_id == allocation.request_id);
    REQUIRE(custom.prev_hash == block.hash());

    std::optional<downstream_work> accepted_work;
    for (int attempt = 0; attempt < 3 && ! accepted_work; ++attempt) {
        auto const job = miner.next();
        if (pays(coinbase_from(job), pool_script(), 2) && job.prev.prev_hash == block.hash()) {
            accepted_work = job;
        }
    }
    REQUIRE(accepted_work);
    constexpr uint32_t accepted_job_id = 91;
    fixture.pool.send(set_custom_mining_job_success{custom.channel_id,
        custom.request_id, accepted_job_id});

    captured_log log;
    fixture.pool.send(submit_shares_error{forwarded.channel_id,
        forwarded.sequence_number, "replaced-job"});
    REQUIRE(fixture.wait_until([&] {
        return log.count("ignoring stale share error replaced-job for sequence 0") >= 1;
    }));
    REQUIRE(log.count("pool refused a valid share") == 0);

    data_chunk const extranonce(miner.opened.extranonce_size, 0x5b);
    auto const nonce = find_nonce(*accepted_work, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 2,
        accepted_work->job.job_id, nonce, accepted_work->prev.ntime_start,
        accepted_work->job.version, extranonce}));
    auto const again = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(again.channel_id == 7);
    REQUIRE(again.sequence_number == 1);
    REQUIRE(again.job_id == accepted_job_id);
    REQUIRE(again.nonce == nonce);
}

TEST_CASE("sv2 JD falls back when the pool rejects a share on the accepted declaration", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_share_refused");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);

    captured_log log;
    fixture.pool.send(submit_shares_error{forwarded.channel_id, forwarded.sequence_number,
        std::string("valid share")});
    require_solo_again(miner, declared.pooled, payout->script);
    REQUIRE(log.count("pool refused a valid share on an accepted job (valid share)") >= 1);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD applies a SetTarget that crosses SetCustomMiningJob to the custom job", "[sv2 jd]") {
    bool full = true;
    SECTION("full-template") {}
    SECTION("coinbase-only") { full = false; }
    auto chain = started_chain(full ? "sv2_jd_crossed_target_full" : "sv2_jd_crossed_target_cb");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = full ? "full-template" : "coinbase-only";
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, full);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, full);

    // Two shares on the declared coinbase, and a target between them.
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto meets = find_nonce(declared.pooled, extranonce, false);
    auto misses = meets + 1;
    for (; misses < 10000; ++misses) {
        if ( ! meets_network_target(share_hash(declared.pooled, extranonce, misses),
            declared.pooled.prev.nbits)) break;
    }
    REQUIRE(misses < 10000);
    if (to_uint256(share_hash(declared.pooled, extranonce, meets))
        > to_uint256(share_hash(declared.pooled, extranonce, misses))) {
        std::swap(meets, misses);
    }
    auto const raised = share_hash(declared.pooled, extranonce, meets);
    REQUIRE(to_uint256(share_hash(declared.pooled, extranonce, misses)) > to_uint256(raised));

    // SetCustomMiningJob is on its way. The pool raised the difficulty before
    // reading it, so the job gets the raised target (sv2-spec 5.3.21), and
    // that SetTarget arrives ahead of the Success.
    fixture.pool.send(set_target{declared.custom.channel_id, raised});
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    auto const submit = [&](uint32_t sequence, uint32_t nonce) {
        fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id,
            sequence, declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
            declared.pooled.job.version, extranonce}));
        auto const local = receive_plain<submit_shares_success>(fixture, miner.socket);
        REQUIRE(local.last_sequence_number == sequence);
    };
    submit(1, misses);
    submit(2, meets);
    // Only the share that meets the raised target goes to the pool.
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);
    REQUIRE(forwarded.nonce == meets);

    // That share met the job's target, so refusing it still ends JD mining.
    captured_log log;
    fixture.pool.send(submit_shares_error{forwarded.channel_id, forwarded.sequence_number,
        "difficulty-too-low"});
    require_solo_again(miner, declared.pooled, payout->script);
    REQUIRE(log.count("pool refused a valid share on an accepted job (difficulty-too-low)") >= 1);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD keeps the custom job target after SetCustomMiningJob.Success", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_kept_target");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});

    // The job was accepted with nTime, so a later SetTarget does not apply to
    // it (sv2-spec 5.3.21). The share error behind the SetTarget is a
    // barrier: once it is logged, the SetTarget has been read.
    hash_digest tiny{};
    tiny[0] = 1;
    captured_log log;
    fixture.pool.send(set_target{declared.custom.channel_id, tiny});
    fixture.pool.send(submit_shares_error{declared.custom.channel_id, 99, "never-sent"});
    REQUIRE(fixture.wait_until([&] {
        return log.count("ignoring share error for unknown sequence 99") >= 1;
    }));

    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, false);
    REQUIRE(to_uint256(share_hash(declared.pooled, extranonce, nonce)) > to_uint256(tiny));
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);
    REQUIRE(forwarded.nonce == nonce);

    // The share met the target the job was accepted with. A refusal is not
    // excused by the later SetTarget.
    fixture.pool.send(submit_shares_error{forwarded.channel_id, forwarded.sequence_number,
        "difficulty-too-low"});
    require_solo_again(miner, declared.pooled, payout->script);
    REQUIRE(log.count("pool refused a valid share on an accepted job (difficulty-too-low)") >= 1);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD closes on a malformed or misaddressed share reply", "[sv2 jd]") {
    enum class fault { truncated, truncated_error, success_channel, error_channel };
    auto which = fault::truncated;
    SECTION("truncated SubmitShares.Success") {}
    SECTION("truncated SubmitShares.Error") { which = fault::truncated_error; }
    SECTION("SubmitShares.Success for the group channel") { which = fault::success_channel; }
    SECTION("SubmitShares.Error for the group channel") { which = fault::error_channel; }
    char const* tag = "sv2_jd_bad_success";
    char const* phrase = "malformed share success";
    if (which == fault::truncated_error) {
        tag = "sv2_jd_truncated_share_error";
        phrase = "malformed share error";
    }
    if (which == fault::success_channel) {
        tag = "sv2_jd_bad_channel";
        phrase = "share success for another channel";
    }
    if (which == fault::error_channel) {
        tag = "sv2_jd_bad_error_channel";
        phrase = "share error for another channel";
    }
    auto chain = started_chain(tag);
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});

    // accept() opened channel 7 and group channel 8. The group id is not the
    // upstream channel, even though mining updates accept either.
    captured_log log;
    if (which == fault::truncated) fixture.pool.send_plain(truncated_share_success());
    else if (which == fault::truncated_error) fixture.pool.send_plain(truncated_share_error());
    else if (which == fault::success_channel) fixture.pool.send(submit_shares_success{8, 0, 1, 1});
    else fixture.pool.send(submit_shares_error{8, 0, "other-channel"});
    require_solo_again(miner, declared.pooled, payout->script);
    REQUIRE(fixture.wait_until([&] { return log.count(phrase) >= 1; }));
    REQUIRE(log.count("pool refused a valid share") == 0);
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD falls back when the pool changes the extranonce prefix of declared work", "[sv2 jd]") {
    bool group = false;
    SECTION("channel prefix") {}
    SECTION("group prefix") { group = true; }
    auto chain = started_chain(group ? "sv2_jd_prefix_group" : "sv2_jd_prefix_channel");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    std::string error;
    auto const payout = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(payout);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);

    // accept() stored an 8-byte prefix of 0x12 and an extranonce size of 8.
    // Eight bytes of 0x34 still fit (8 + 8 <= 32) and are not that prefix.
    data_chunk const prefix(8, 0x34);
    captured_log log;
    fixture.pool.send(set_extranonce_prefix{group ? uint32_t{8} : uint32_t{7}, prefix});
    if ( ! group) {
        require_solo_again(miner, declared.pooled, payout->script);
        REQUIRE(fixture.wait_until([&] {
            return log.count("pool changed the extranonce prefix of declared work") >= 1;
        }));
        fixture.eof(fixture.pool.socket);
        fixture.eof(fixture.jds.socket);
        require_no_reconnect(fixture);
        return;
    }

    // A prefix addressed to the group is ignored, so this declaration keeps
    // the prefix it was built with and neither upstream closes.
    auto pool_quiet = fixture.begin_read(fixture.pool.socket, 1);
    auto jds_quiet = fixture.begin_read(fixture.jds.socket, 1);
    auto miner_quiet = fixture.begin_read(miner.socket, 1);
    REQUIRE_FALSE(fixture.wait_until([&] {
        return pool_quiet->done || jds_quiet->done || miner_quiet->done;
    }, 300ms));
    REQUIRE(log.count("pool changed the extranonce prefix of declared work") == 0);
    // Cancel so the next read on each socket starts at a frame boundary.
    std::error_code cancel_error;
    fixture.pool.socket.cancel(cancel_error);
    REQUIRE_FALSE(cancel_error);
    fixture.jds.socket.cancel(cancel_error);
    REQUIRE_FALSE(cancel_error);
    miner.socket.cancel(cancel_error);
    REQUIRE_FALSE(cancel_error);
    REQUIRE(fixture.wait_until([&] {
        return pool_quiet->done && jds_quiet->done && miner_quiet->done;
    }));

    // The custom job is still in flight. Accepting it and forwarding a share
    // is the declaration staying up after the ignored prefix.
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, false);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const local = receive_plain<submit_shares_success>(fixture, miner.socket);
    REQUIRE(local.channel_id == miner.opened.channel_id);
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);
    REQUIRE(forwarded.nonce == nonce);
    REQUIRE(log.count("pool changed the extranonce prefix of declared work") == 0);
}

TEST_CASE("sv2 JD pushes a block found before DeclareMiningJob.Success once", "[sv2 jd]") {
    // SetCustomMiningJob is sent only from install(), and full-template install()
    // runs only on DeclareMiningJob.Success. A block therefore cannot be found
    // after SetCustomMiningJob.Success and before that declare success. The
    // order this client does produce is a block on the optimistic pool coinbase
    // while the declare is still outstanding.
    //
    // No submission pipeline: organize() would connect the block and the new tip
    // would retire this declaration before the success could be delivered. The
    // proof's block bit is set by the mining engine before that connect.
    auto chain = started_chain("sv2_jd_early_block");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true, false);
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, true);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const local = receive_plain<submit_shares_success>(fixture, miner.socket);
    REQUIRE(local.channel_id == miner.opened.channel_id);
    REQUIRE(local.last_sequence_number == 1);
    expect_idle(fixture, fixture.jds.socket);

    fixture.jds.send(declare_mining_job_success{declared.declaration.request_id, {9, 8, 7}});
    auto const pushed = fixture.jds.receive<push_solution>();
    REQUIRE(fixture.jds.frames.empty());
    data_chunk full = declared.pooled.prefix;
    full.insert(full.end(), extranonce.begin(), extranonce.end());
    REQUIRE(full.size() == 8 + jd_session::min_extranonce_size);
    REQUIRE(pushed.extranonce == full);
    REQUIRE(pushed.prev_hash == declared.pooled.prev.prev_hash);
    REQUIRE(pushed.nonce == nonce);
    REQUIRE(pushed.ntime == declared.pooled.prev.ntime_start);
    REQUIRE(pushed.nbits == declared.pooled.prev.nbits);
    REQUIRE(pushed.version == declared.pooled.job.version);

    auto const custom = fixture.pool.receive<set_custom_mining_job>();
    REQUIRE(custom.channel_id == 7);
    REQUIRE(custom.request_id == declared.declaration.request_id);
    REQUIRE(custom.mining_job_token == data_chunk{9, 8, 7});
    constexpr uint32_t custom_job_id = 77;
    fixture.pool.send(set_custom_mining_job_success{custom.channel_id,
        custom.request_id, custom_job_id});
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == custom_job_id);
    REQUIRE(forwarded.nonce == nonce);
    REQUIRE(forwarded.extranonce == data_chunk(full.begin() + 8, full.end()));
    // SetCustomMiningJob.Success flushes the cached share and must not push again.
    REQUIRE(fixture.jds.frames.empty());
    expect_idle(fixture, fixture.jds.socket);

    // The pool may reach this block's tip, from the PushSolution above, before
    // it answers the share that found it, and call the job unknown. That is a
    // race on the share's own block, not a refusal of current work.
    captured_log log;
    fixture.pool.send(submit_shares_error{forwarded.channel_id, forwarded.sequence_number,
        "invalid-job-id"});
    REQUIRE(fixture.wait_until([&] {
        return log.count("ignoring share error invalid-job-id for the block found by sequence 0") >= 1;
    }));
    REQUIRE(log.count("pool refused a valid share") == 0);
    expect_idle(fixture, fixture.jds.socket);
}

TEST_CASE("sv2 JD coinbase-only does not push a block to the JDS", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_coinbase_block");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = "coinbase-only";
    // The custom job is outstanding across the share's organize check.
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, false);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, false);
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, true);
    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const local = receive_plain<submit_shares_success>(fixture, miner.socket);
    REQUIRE(local.last_sequence_number == 1);
    expect_idle(fixture, fixture.jds.socket);

    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    auto const forwarded = fixture.pool.receive<submit_shares_extended>();
    REQUIRE(forwarded.channel_id == 7);
    REQUIRE(forwarded.sequence_number == 0);
    REQUIRE(forwarded.job_id == 77);
    REQUIRE(forwarded.nonce == nonce);
    REQUIRE(fixture.jds.frames.empty());
    expect_idle(fixture, fixture.jds.socket);
}

TEST_CASE("sv2 JD pushes a block only for the declaration it was mined on", "[sv2 jd]") {
    // A replacement leaves a channel's recent jobs valid, and a proof can be
    // in flight when its declaration is replaced. Either way a block can come
    // from a coinbase the JDS no longer holds. The listener still submits it
    // locally; it must not be pushed against the job the JDS accepted since.
    bool current = false;
    SECTION("older declaration") {}
    SECTION("current declaration") { current = true; }
    auto chain = started_chain(current ? "sv2_jd_push_current" : "sv2_jd_push_older");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    // Both declarations stay outstanding past connect_bodies.
    configuration.jd.response_timeout_seconds = 30;
    fixture.start(configuration, &chain->chain());
    handshake_upstreams(fixture, true);
    fixture.await(fixture.ready);
    REQUIRE_NOTHROW(fixture.ready.get());
    // Through DeclareMiningJob.Success, from which PushSolution is defined.
    auto const declare = [&] {
        auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
        fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
            {1, 2, 3}, output_bytes(pool_output_list())});
        auto const declaration = fixture.jds.receive<declare_mining_job>();
        REQUIRE(declaration.request_id == allocation.request_id);
        auto const notice = fixture.client->notice();
        REQUIRE(notice);
        REQUIRE(notice->pool);
        fixture.jds.send(declare_mining_job_success{declaration.request_id, {9, 8, 7}});
        auto const custom = fixture.pool.receive<set_custom_mining_job>();
        REQUIRE(custom.request_id == declaration.request_id);
        return notice;
    };
    auto const older = declare();
    auto const block = test::mine_block(older->previous, 2, uint32_t(zulu_time()), 0, {}, 0);
    std::vector<domain::chain::block> const blocks{block};
    REQUIRE(chain->organizer().add_headers(test::headers_of(blocks)).headers_added == 1);
    test::persist_headers(*chain, blocks, 2);
    test::connect_bodies(*chain, blocks, 2);
    auto const latest = declare();
    REQUIRE(latest->pooled.generation != older->pooled.generation);

    auto const& mined = current ? latest->pooled : older->pooled;
    node::mining::pool_proof proof;
    proof.generation = mined.generation;
    proof.prev_hash = mined.tmpl.previous_block_hash;
    proof.upstream_extranonce.assign(mined.upstream_extranonce_size, 0x44);
    proof.full_extranonce = mined.upstream_extranonce_prefix;
    proof.full_extranonce.insert(proof.full_extranonce.end(),
        proof.upstream_extranonce.begin(), proof.upstream_extranonce.end());
    proof.version = mined.tmpl.version;
    proof.ntime = mined.tmpl.current_time;
    proof.nonce = 5;
    proof.bits = mined.tmpl.bits;
    proof.block = true;
    captured_log log;
    fixture.client->observe_share(proof);
    if ( ! current) {
        REQUIRE(fixture.wait_until([&] {
            return log.count("Block from replaced declaration "
                + std::to_string(mined.generation) + " is submitted locally, not to the JDS") >= 1;
        }));
        expect_idle(fixture, fixture.jds.socket);
        return;
    }
    auto const pushed = fixture.jds.receive<push_solution>();
    REQUIRE(pushed.extranonce == proof.full_extranonce);
    REQUIRE(pushed.prev_hash == block.hash());
    REQUIRE(pushed.nonce == proof.nonce);
    REQUIRE(pushed.ntime == proof.ntime);
    REQUIRE(pushed.nbits == proof.bits);
    REQUIRE(pushed.version == proof.version);
    REQUIRE(fixture.jds.frames.empty());
    expect_idle(fixture, fixture.jds.socket);
    REQUIRE(log.count("is submitted locally, not to the JDS") == 0);
}

TEST_CASE("sv2 JD pushes a block whose share misses a harder downstream target", "[sv2 jd]") {
    // A device maximum can make a downstream share target harder than the
    // network's. A hash between the two is refused as a share, but it is a
    // block on the pool coinbase. The JDS gets it; the pool gets no share.
    //
    // No submission pipeline: a connected block would move the tip and start
    // the next declaration on the JDS socket.
    auto chain = started_chain("sv2_jd_refused_block");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});
    data_chunk const extranonce(miner.opened.extranonce_size, 0x5a);
    auto const nonce = find_nonce(declared.pooled, extranonce, true);
    auto const solved = to_uint256(share_hash(declared.pooled, extranonce, nonce));
    REQUIRE(solved > 0);
    auto const harder = to_hash_digest(solved - 1);
    fixture.write(miner.socket, frame(update_channel{miner.opened.channel_id, 0.f, harder}));
    auto const retarget = receive_plain<set_target>(fixture, miner.socket);
    REQUIRE(retarget.channel_id == miner.opened.channel_id);
    REQUIRE(retarget.target == harder);

    fixture.write(miner.socket, frame(submit_shares_extended{miner.opened.channel_id, 1,
        declared.pooled.job.job_id, nonce, declared.pooled.prev.ntime_start,
        declared.pooled.job.version, extranonce}));
    auto const refused = receive_plain<submit_shares_error>(fixture, miner.socket);
    REQUIRE(refused.channel_id == miner.opened.channel_id);
    REQUIRE(refused.sequence_number == 1);
    REQUIRE(refused.error_code == node::mining::error_difficulty_too_low);
    auto const pushed = fixture.jds.receive<push_solution>();
    data_chunk full = declared.pooled.prefix;
    full.insert(full.end(), extranonce.begin(), extranonce.end());
    REQUIRE(pushed.extranonce == full);
    REQUIRE(pushed.prev_hash == declared.pooled.prev.prev_hash);
    REQUIRE(pushed.nonce == nonce);
    REQUIRE(pushed.ntime == declared.pooled.prev.ntime_start);
    REQUIRE(pushed.nbits == declared.pooled.prev.nbits);
    REQUIRE(pushed.version == declared.pooled.job.version);
    REQUIRE(fixture.jds.frames.empty());
    expect_idle(fixture, fixture.jds.socket);
    // accept() gave the upstream channel the maximum target, so a forwarded
    // share would be here.
    REQUIRE(fixture.pool.frames.empty());
    expect_idle(fixture, fixture.pool.socket);
}

TEST_CASE("sv2 JD opens a new channel on the live pool coinbase without SetExtranoncePrefix", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_open_pool");
    client_fixture fixture;
    auto const configuration = settings(fixture.pool, fixture.jds);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    // Opens while the declaration is still solo. The switch that follows is
    // the SetExtranoncePrefix path; this case starts a connection afterwards.
    miner_link early(fixture, provider.port);
    auto const declared = declare_local_template(fixture, early, true);
    fixture.pool.send(set_custom_mining_job_success{declared.custom.channel_id,
        declared.custom.request_id, 77});

    ::asio::ip::tcp::socket late(fixture.io);
    auto connected = std::make_shared<operation>();
    late.async_connect({::asio::ip::address_v4::loopback(), provider.port},
        [connected](std::error_code error) {
            connected->error = error;
            connected->done = true;
        });
    REQUIRE(fixture.wait_until([&] { return connected->done; }));
    REQUIRE_FALSE(connected->error);
    setup_connection setup;
    setup.protocol = setup_connection::protocol_mining;
    setup.min_version = 2;
    setup.max_version = 2;
    fixture.write(late, frame(setup));
    REQUIRE(receive_plain<setup_connection_success>(fixture, late).used_version == 2);
    hash_digest target;
    target.fill(0xff);
    fixture.write(late, frame(open_extended_mining_channel{1, "late", 0.f, target,
        node::mining::jd_downstream_extranonce_size}));

    auto const opened_frame = read_plain_frame(fixture, late);
    auto const job_frame = read_plain_frame(fixture, late);
    auto const prev_frame = read_plain_frame(fixture, late);
    // The whole activation, in order: success, future job, SetNewPrevHash.
    // A corrected prefix is its own frame and would land before the job.
    REQUIRE(opened_frame.header.msg_type == open_extended_mining_channel_success::message_type);
    REQUIRE(job_frame.header.msg_type == new_extended_mining_job::message_type);
    REQUIRE(prev_frame.header.msg_type == mining_set_new_prev_hash::message_type);
    auto const opened = decode<open_extended_mining_channel_success>(opened_frame.bytes);
    REQUIRE(opened.request_id == 1);
    REQUIRE(opened.extranonce_size == node::mining::jd_downstream_extranonce_size);
    REQUIRE(opened.extranonce_prefix.size() == 8 + node::mining::jd_allocation_size);
    REQUIRE(std::equal(opened.extranonce_prefix.begin(), opened.extranonce_prefix.begin() + 8,
        data_chunk(8, 0x12).begin()));
    auto const job = decode<new_extended_mining_job>(job_frame.bytes);
    auto const prev = decode<mining_set_new_prev_hash>(prev_frame.bytes);
    REQUIRE(job.channel_id == opened.channel_id);
    REQUIRE_FALSE(job.ntime_start.has_value());
    REQUIRE(prev.channel_id == opened.channel_id);
    REQUIRE(prev.job_id == job.job_id);
    downstream_work const work{opened.extranonce_prefix, opened.extranonce_size, job, prev};
    REQUIRE(pays(coinbase_from(work), pool_script(), 2));
}

TEST_CASE("sv2 JD installs a pool publication once while a template fetch is in flight", "[sv2 jd]") {
    // Coinbase-only publishes on the allocate token, which is the notice a
    // downstream fetch can observe. One channel gets that coinbase once.
    // Opening another channel on the same connection must not install it again:
    // a second apply would emit another job id for the first channel.
    auto chain = started_chain("sv2_jd_publish_once");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = "coinbase-only";
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, false);
    miner_link miner(fixture, provider.port);
    auto const declared = declare_local_template(fixture, miner, false);
    REQUIRE(pays(coinbase_from(declared.pooled), pool_script(), 2));
    std::error_code error;
    fixture.io.restart();
    fixture.io.poll();
    REQUIRE(miner.socket.available(error) == 0);
    REQUIRE_FALSE(error);

    hash_digest target;
    target.fill(0xff);
    fixture.write(miner.socket, frame(open_extended_mining_channel{2, "other", 0.f, target,
        node::mining::jd_downstream_extranonce_size}));
    auto const opened = receive_plain<open_extended_mining_channel_success>(fixture, miner.socket);
    REQUIRE(opened.request_id == 2);
    REQUIRE(opened.channel_id != miner.opened.channel_id);
    REQUIRE(opened.extranonce_prefix.size() == declared.pooled.prefix.size());
    REQUIRE(opened.extranonce_prefix != declared.pooled.prefix);
    REQUIRE(std::equal(opened.extranonce_prefix.begin(), opened.extranonce_prefix.begin() + 8,
        data_chunk(8, 0x12).begin()));
    auto const job_frame = read_plain_frame(fixture, miner.socket);
    auto const prev_frame = read_plain_frame(fixture, miner.socket);
    REQUIRE(job_frame.header.msg_type == new_extended_mining_job::message_type);
    REQUIRE(prev_frame.header.msg_type == mining_set_new_prev_hash::message_type);
    auto const job = decode<new_extended_mining_job>(job_frame.bytes);
    auto const prev = decode<mining_set_new_prev_hash>(prev_frame.bytes);
    REQUIRE(job.channel_id == opened.channel_id);
    REQUIRE(prev.channel_id == opened.channel_id);
    REQUIRE(prev.job_id == job.job_id);
    REQUIRE(job.job_id != declared.pooled.job.job_id);
    REQUIRE(job.coinbase_tx_prefix == declared.pooled.job.coinbase_tx_prefix);
    REQUIRE(job.coinbase_tx_suffix == declared.pooled.job.coinbase_tx_suffix);
    downstream_work const second{opened.extranonce_prefix, opened.extranonce_size, job, prev};
    REQUIRE(pays(coinbase_from(second), pool_script(), 2));
    fixture.io.restart();
    fixture.io.poll();
    REQUIRE(miner.socket.available(error) == 0);
    REQUIRE_FALSE(error);
}

TEST_CASE("sv2 JD reports the summed downstream hash rate on the upstream channel", "[sv2 jd]") {
    // sv2-spec 5.3.7 and 5.3.9: a proxy that aggregates downstream channels into
    // one upstream channel keeps the pool told their summed nominal hash rate.
    auto chain = started_chain("sv2_jd_hash_rate");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    // The token request stays unanswered while the sums are checked.
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    // The max_target the upstream channel was opened with.
    hash_digest unlimited;
    unlimited.fill(0xff);
    auto const next_update = [&](float expected) {
        auto const update = fixture.pool.receive<update_channel>();
        REQUIRE(update.channel_id == 7);
        REQUIRE(update.nominal_hash_rate == expected);
        REQUIRE(update.max_target == unlimited);
    };

    miner_link first(fixture, provider.port, 1000.f);
    next_update(1000.f);

    // The same rate again leaves the sum as it was. The unknown channel id is
    // answered only after that update has been processed.
    auto same = frame(update_channel{first.opened.channel_id, 1000.f, unlimited});
    auto const unknown = frame(update_channel{0xffffffffu, 0.f, unlimited});
    same.insert(same.end(), unknown.begin(), unknown.end());
    fixture.write(first.socket, std::move(same));
    REQUIRE(receive_plain<update_channel_error>(fixture, first.socket).channel_id == 0xffffffffu);

    // A repeated 1000 would arrive before this sum.
    miner_link second(fixture, provider.port, 500.f);
    next_update(1500.f);

    // Both changes land inside the one-second hold that follows that update,
    // so the pool gets their latest sum once, never 2500.
    auto burst = frame(update_channel{first.opened.channel_id, 2000.f, unlimited});
    auto const latest = frame(update_channel{first.opened.channel_id, 3000.f, unlimited});
    burst.insert(burst.end(), latest.begin(), latest.end());
    fixture.write(first.socket, std::move(burst));
    next_update(3500.f);

    fixture.write(first.socket, frame(close_channel{first.opened.channel_id, "done"}));
    next_update(500.f);

    // A closed connection leaves the sum like a closed channel. No miner is left.
    std::error_code ignored;
    second.socket.close(ignored);
    next_update(0.f);
}

TEST_CASE("sv2 JD opens the upstream channel with the hash rate already connected", "[sv2 jd]") {
    bool early = true;
    SECTION("miner connected before the channel request") {}
    SECTION("miner connected while the channel request is outstanding") { early = false; }
    auto chain = started_chain(early ? "sv2_jd_open_rate" : "sv2_jd_open_rate_late");
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    fixture.pool.handshake();
    fixture.jds.handshake();
    (void)fixture.pool.receive<setup_connection>();
    (void)fixture.jds.receive<setup_connection>();
    fixture.jds.send(setup_connection_success{2, 0});
    answer_extensions(fixture, false);
    // Solo work does not wait for the pool, so a miner can be mining before
    // the upstream channel exists.
    std::optional<miner_link> miner;
    if (early) miner.emplace(fixture, provider.port, 1500.f);
    auto const request = fixture.open();
    REQUIRE(request.nominal_hash_rate == (early ? 1500.f : 0.f));
    if ( ! early) miner.emplace(fixture, provider.port, 1500.f);
    fixture.accept(request);
    if ( ! early) {
        // The request went out with zero. The open channel reports the change.
        auto const update = fixture.pool.receive<update_channel>();
        REQUIRE(update.channel_id == 7);
        REQUIRE(update.nominal_hash_rate == 1500.f);
        REQUIRE(update.max_target == request.max_target);
    }

    // A repeat of the sum the pool already has would arrive before this one.
    miner_link other(fixture, provider.port, 500.f);
    auto const update = fixture.pool.receive<update_channel>();
    REQUIRE(update.channel_id == 7);
    REQUIRE(update.nominal_hash_rate == 2000.f);
    REQUIRE(update.max_target == request.max_target);
}

TEST_CASE("sv2 JD keeps mining after the pool refuses a hash rate update", "[sv2 jd]") {
    enum class reply { refused, group_channel, truncated };
    auto which = reply::refused;
    SECTION("UpdateChannel.Error for the channel") {}
    SECTION("UpdateChannel.Error for the group channel") { which = reply::group_channel; }
    SECTION("truncated UpdateChannel.Error") { which = reply::truncated; }
    char const* tag = "sv2_jd_rate_refused";
    if (which == reply::group_channel) tag = "sv2_jd_rate_group";
    if (which == reply::truncated) tag = "sv2_jd_rate_truncated";
    auto chain = started_chain(tag);
    client_fixture fixture;
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.response_timeout_seconds = 30;
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true);
    miner_link miner(fixture, provider.port, 1000.f);
    auto const update = fixture.pool.receive<update_channel>();
    REQUIRE(update.channel_id == 7);
    REQUIRE(update.nominal_hash_rate == 1000.f);

    captured_log log;
    if (which == reply::refused) {
        fixture.pool.send(update_channel_error{7, "max-target-out-of-range"});
        REQUIRE(fixture.wait_until([&] {
            return log.count("Pool refused the channel hash rate update (max-target-out-of-range)") >= 1;
        }));
        // sv2-spec 5.3.8: the pool keeps the channel as it was. The declaration
        // completes on it and the miner moves onto the pool coinbase.
        auto const declared = declare_local_template(fixture, miner, true);
        REQUIRE(declared.custom.channel_id == 7);
        // The refused 1000 is not sent again; the next change is.
        hash_digest unlimited;
        unlimited.fill(0xff);
        fixture.write(miner.socket, frame(update_channel{miner.opened.channel_id, 2000.f, unlimited}));
        auto const changed = fixture.pool.receive<update_channel>();
        REQUIRE(changed.channel_id == 7);
        REQUIRE(changed.nominal_hash_rate == 2000.f);
        REQUIRE(log.count("continuing solo mining") == 0);
        return;
    }

    // accept() opened channel 7 in group 8. Only channel 7 is ever updated, so
    // an error for the group, or one that does not parse, ends the attempt.
    (void)fixture.jds.receive<allocate_mining_job_token>();
    if (which == reply::group_channel) fixture.pool.send(update_channel_error{8, "invalid-channel-id"});
    else fixture.pool.send_plain(truncated_update_error());
    fixture.eof(fixture.pool.socket);
    fixture.eof(fixture.jds.socket);
    REQUIRE(fixture.wait_until([&] {
        return log.count("invalid upstream channel update error") >= 1;
    }));
    require_no_reconnect(fixture);
}

TEST_CASE("sv2 JD client declares payout outputs only after the verify node computes the same", "[sv2 jd]") {
    bool full = true;
    SECTION("full-template") {}
    SECTION("coinbase-only") { full = false; }
    auto chain = started_chain(full ? "sv2_jd_verify_full" : "sv2_jd_verify_coin");
    client_fixture fixture;
    fake_upstream verify{fixture, 6};
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = full ? "full-template" : "coinbase-only";
    configuration.jd.verify_address = "127.0.0.1:" + std::to_string(verify.port);
    configuration.jd.verify_authority_public_key = noise_authority_key(verify.authority.public_key());
    std::string error;
    auto const solo = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(solo);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, full, nullptr, true);
    open_verify(verify);
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), solo->script, 1));
    auto const tip = chain->chain().chain_view();
    REQUIRE(tip);
    auto const round = complete_payout(fixture, miner, full, true,
        tip->connected_tip_height + 1, &verify);
    fixture.pool.send(set_custom_mining_job_success{round.custom.channel_id,
        round.custom.request_id, 77});
    auto quiet = fixture.begin_read(fixture.pool.socket, 1);
    CHECK_FALSE(fixture.wait_until([&] { return quiet->done; }, 300ms));
}

TEST_CASE("sv2 JD client rebuilds verify node outputs sent as 0x07 chunks once that node grants 0x4C54", "[sv2 jd]") {
    auto chain = started_chain("sv2_jd_verify_chunks");
    client_fixture fixture;
    fake_upstream verify{fixture, 6};
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.mode = "full-template";
    configuration.jd.verify_address = "127.0.0.1:" + std::to_string(verify.port);
    configuration.jd.verify_authority_public_key = noise_authority_key(verify.authority.public_key());
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true, nullptr, true);
    open_verify(verify, true, true);
    miner_link miner(fixture, provider.port);
    auto const tip = chain->chain().chain_view();
    REQUIRE(tip);
    auto const round = complete_payout(fixture, miner, true, true,
        tip->connected_tip_height + 1, &verify, true);
    REQUIRE(round.custom.request_id == 1);
}

TEST_CASE("sv2 JD verify node disagreement or refusal closes every upstream", "[sv2 jd]") {
    bool grant = true;
    bool chunk = false;
    SECTION("other outputs") {}
    SECTION("no Requested Payout Outputs") { grant = false; }
    SECTION("a 0x07 chunk without 0x4C54") { chunk = true; }
    auto chain = started_chain( ! grant ? "sv2_jd_verify_grant"
        : chunk ? "sv2_jd_verify_chunk" : "sv2_jd_verify_differ");
    client_fixture fixture;
    fake_upstream verify{fixture, 6};
    auto configuration = settings(fixture.pool, fixture.jds);
    configuration.jd.verify_address = "127.0.0.1:" + std::to_string(verify.port);
    configuration.jd.verify_authority_public_key = noise_authority_key(verify.authority.public_key());
    std::string error;
    auto const solo = node::mining::payout_from_address(configuration.mining.address,
        domain::config::network::regtest, error);
    REQUIRE(solo);
    provider_run provider(fixture, configuration, chain);
    handshake_upstreams(fixture, true, nullptr, true);
    open_verify(verify, grant);
    miner_link miner(fixture, provider.port);
    REQUIRE(pays(coinbase_from(miner.work), solo->script, 1));
    if (grant) {
        auto const allocation = fixture.jds.receive<allocate_mining_job_token>();
        auto const reserved = output_bytes(paid_split(false));
        fixture.jds.send(allocate_mining_job_token_success{allocation.request_id,
            {1, 2, 3}, reserved});
        auto const request = fixture.jds.receive<request_payout_outputs>();
        request_payout_outputs_success success;
        success.request_id = request.request_id;
        success.coinbase_tx_outputs = reserved;
        success.coinbase_prefix = answered_prefix(request);
        fixture.jds.send(success);
        expect_verify_request(fixture, verify, request);
        if (chunk) {
            // The verify node granted 0x5052 only, so it may not chunk.
            verify.send(payout_outputs_chunk{success.request_id, reserved});
        }
        // One satoshi moved from one payee to the other.
        auto other = paid_split(false);
        other.front().set_value(other.front().value() + 1);
        other.back().set_value(other.back().value() - 1);
        if ( ! chunk) {
            verify.send(verify_payout_outputs_success{success.request_id, success.flags,
                0, 0, 0, output_bytes(other), success.coinbase_prefix});
        }
    }
    // Without the grant no declaration starts: the client never became ready.
    auto pool_closed = fixture.begin_read(fixture.pool.socket, 1);
    auto jds_closed = fixture.begin_read(fixture.jds.socket, 1);
    auto verify_closed = fixture.begin_read(verify.socket, 1);
    auto pending = fixture.begin_read(miner.socket, 1);
    REQUIRE(fixture.wait_until([&] {
        return pool_closed->done && jds_closed->done && verify_closed->done;
    }));
    REQUIRE(pool_closed->error == ::asio::error::eof);
    REQUIRE(jds_closed->error == ::asio::error::eof);
    REQUIRE(verify_closed->error == ::asio::error::eof);
    CHECK_FALSE(pending->done);
    solo_job(fixture, provider.port, solo->script);
    require_no_reconnect(fixture);
}
