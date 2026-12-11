// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <test_helpers.hpp>
#include <kth/node.hpp>
#include <chrono>
#include <sstream>

using namespace kth;

#if defined(KTH_CURRENCY_BCH)
TEST_CASE("full node retains explicit chipnet context when the port is customized", "[node][network_context]") {
    node::parser parser(domain::config::network::mainnet);
    std::ostringstream errors;
    char const* argv[]{"kth", "--network", "chipnet", "--net.inbound_port", "12345"};
    REQUIRE(parser.parse(5, argv, errors));
    auto config = parser.configured;
    struct owned_directory {
        path directory = std::filesystem::temp_directory_path() /
            ("kth_full_node_network_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        bool owned = std::filesystem::create_directory(directory);
        ~owned_directory() { if (owned) { std::error_code ec; std::filesystem::remove_all(directory, ec); } }
    } storage;
    REQUIRE(storage.owned);
    config.database.directory = storage.directory;
    {
        database::data_base db(config.database);
        REQUIRE(db.create(node::full_node::get_genesis_block(config.net)));
    }
    node::full_node instance(config);
    REQUIRE(instance.chain().start(get_disk_magic(config.net)));
    auto const state = instance.chain().chain_state();
    REQUIRE(state);
    CHECK(state->network() == config.net);
}

#endif

#if defined(KTH_CURRENCY_BCH)
TEST_CASE("full node retains explicit tempnet context when wire identity is shared", "[node][network_context]") {
    node::parser parser(domain::config::network::mainnet);
    std::ostringstream errors;
    char const* argv[]{"kth", "--network", "tempnet"};
    REQUIRE(parser.parse(3, argv, errors));
    auto config = parser.configured;
    struct owned_directory {
        path directory = std::filesystem::temp_directory_path() /
            ("kth_full_node_network_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        bool owned = std::filesystem::create_directory(directory);
        ~owned_directory() { if (owned) { std::error_code ec; std::filesystem::remove_all(directory, ec); } }
    } storage;
    REQUIRE(storage.owned);
    config.database.directory = storage.directory;
    {
        database::data_base db(config.database);
        REQUIRE(db.create(node::full_node::get_genesis_block(config.net)));
    }
    node::full_node instance(config);
    REQUIRE(instance.chain().start(get_disk_magic(config.net)));
    auto const state = instance.chain().chain_state();
    REQUIRE(state);
    CHECK(state->network() == config.net);
}

TEST_CASE("pruning full node advertises NODE_NETWORK_LIMITED instead of NODE_NETWORK",
          "[node][network_context][prune]") {
    using service = domain::message::version::service;
    auto const full_bit = uint64_t(service::node_network);
    auto const limited_bit = uint64_t(service::node_network_limited);

    {
        node::parser parser(domain::config::network::regtest);
        std::ostringstream errors;
        char const* argv[]{"kth", "--network", "regtest"};
        REQUIRE(parser.parse(3, argv, errors));
        node::full_node unpruned(parser.configured);
        CHECK((unpruned.network_settings().services & full_bit) != 0);
        CHECK((unpruned.network_settings().services & limited_bit) == 0);
    }

    {
        node::parser parser(domain::config::network::regtest);
        std::ostringstream errors;
        char const* argv[]{"kth", "--network", "regtest", "--db.prune_keep_blocks", "288"};
        REQUIRE(parser.parse(5, argv, errors));
        node::full_node pruned(parser.configured);
        CHECK((pruned.network_settings().services & full_bit) == 0);
        CHECK((pruned.network_settings().services & limited_bit) != 0);
    }
}

#endif

#if defined(KTH_CURRENCY_BCH) && ! defined(KTH_DB_READONLY)
// A network made from chipnet with a wire identifier of its own, as the
// temporary networks that try a proposal are.
TEST_CASE("a database is initialized for the configured network when the identifier is not the network's", "[node][network_context]") {
    node::parser parser(domain::config::network::mainnet);
    std::ostringstream errors;
    char const* argv[]{"kth", "--network", "chipnet", "--net.identifier", "2933569506"};
    REQUIRE(parser.parse(5, argv, errors));
    auto config = parser.configured;
    REQUIRE(config.net == domain::config::network::chipnet);
    REQUIRE(config.network.identifier == 0xaedab7e2);

    struct owned_directory {
        path directory = std::filesystem::temp_directory_path() /
            ("kth_full_node_network_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        bool owned = std::filesystem::create_directory(directory);
        ~owned_directory() { if (owned) { std::error_code ec; std::filesystem::remove_all(directory, ec); } }
    } storage;
    REQUIRE(storage.owned);
    // The executor creates the database directory itself, and its log files
    // must not be what creates it.
    config.database.directory = storage.directory / "chain";
    config.network.debug_file = storage.directory / "debug.log";
    config.network.error_file = storage.directory / "error.log";
    config.network.outbound_connections = 0;
    config.network.inbound_connections = 0;
    {
        node::executor initialiser(config, false);
        REQUIRE(initialiser.do_initchain("network context"));
    }

    node::full_node instance(config);
    REQUIRE(instance.chain().start(get_disk_magic(config.net)));
    auto const genesis = instance.chain().get_block_hash(0);
    REQUIRE(genesis);
    CHECK(*genesis == domain::chain::block::genesis_chipnet().hash());
    CHECK(*genesis != domain::chain::block::genesis_mainnet().hash());
}
#endif
