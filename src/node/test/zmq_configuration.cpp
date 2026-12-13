// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>

#include <kth/node.hpp>
#include <kth/node/zmq/notifications.hpp>

// getzmqnotifications exists in a build with the JSON-RPC server.
#if defined(KTH_WITH_RPC)
#include "../../blockchain/test/reorg_chain_fixture.hpp"

#include <kth/node/mining/job_store.hpp>
#include <kth/node/rpc/dispatch.hpp>
#include <kth/node/zmq/rpc.hpp>
#endif

using namespace kth;
using namespace kth::node::zmq;

namespace {

int process_id() {
#if defined(_WIN32)
    return ::_getpid();
#else
    return ::getpid();
#endif
}

// Writes a flat config file for the duration of a test.
struct config_file {
    explicit config_file(std::string const& tag, std::string const& text)
        : path_(std::filesystem::temp_directory_path() / ("kth_cfg_" + tag + "_" + std::to_string(process_id()) + ".cfg"))
    {
        std::ofstream(path_) << text << "\n";
    }
    ~config_file() { std::error_code ec; std::filesystem::remove(path_, ec); }
    std::filesystem::path const& path() const { return path_; }
private:
    std::filesystem::path path_;
};

std::string refusal_for(std::string_view address) {
    node::zmq_settings settings;
    settings.pubhashblock = std::string{address};
    return node::zmq_refusal(settings);
}

} // namespace

TEST_CASE("zmq settings default to nothing published, 1000 messages queued", "[zmq configuration]") {
    node::zmq_settings const settings;
    CHECK(settings.pubhashblock.empty());
    CHECK(settings.pubhashtx.empty());
    CHECK(settings.pubrawblock.empty());
    CHECK(settings.pubrawtx.empty());
    CHECK(settings.pubhashblockhwm == 1000u);
    CHECK(settings.pubhashtxhwm == 1000u);
    CHECK(settings.pubrawblockhwm == 1000u);
    CHECK(settings.pubrawtxhwm == 1000u);
    CHECK(notifications(settings).empty());
    REQUIRE(endpoints(settings));
    CHECK(endpoints(settings)->empty());
    CHECK(node::zmq_refusal(settings).empty());
}

TEST_CASE("zmq settings survive network selection and config loading", "[zmq configuration][parser]") {
    node::parser parser(domain::config::network::mainnet);
    char const* argv[]{"kth", "--network", "regtest",
        "--zmq.pubhashblock", "tcp://127.0.0.1:28332",
        "--zmq.pubrawtx", "tcp://*:28333", "--zmq.pubrawtxhwm", "50"};
    std::ostringstream error;
    REQUIRE(parser.parse(9, argv, error));
    CHECK(parser.configured.zmq.pubhashblock == "tcp://127.0.0.1:28332");
    CHECK(parser.configured.zmq.pubrawtx == "tcp://*:28333");
    CHECK(parser.configured.zmq.pubrawtxhwm == 50u);
    CHECK(parser.configured.zmq.pubhashtx.empty());

    config_file file("zmq", "zmq.pubhashtx=tcp://[::1]:28334\nzmq.pubhashtxhwm=7");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    CHECK(from_file.configured.zmq.pubhashtx == "tcp://[::1]:28334");
    CHECK(from_file.configured.zmq.pubhashtxhwm == 7u);
}

TEST_CASE("zmq settings the publisher cannot serve stop the parser", "[zmq configuration][parser]") {
    SECTION("on the command line") {
        node::parser parser(domain::config::network::regtest);
        char const* argv[]{"kth", "--network", "regtest", "--zmq.pubrawblock", "ipc:///tmp/kth"};
        std::ostringstream error;
        CHECK_FALSE(parser.parse(5, argv, error));
        CHECK(error.str().find("zmq.pubrawblock: 'ipc:///tmp/kth' is not a tcp:// address") != std::string::npos);
    }
    SECTION("in the configuration file") {
        config_file file("zmq_hwm", "zmq.pubhashtx=tcp://127.0.0.1:0\nzmq.pubhashtxhwm=0");
        node::parser parser(domain::config::network::regtest);
        std::ostringstream error;
        CHECK_FALSE(parser.parse_from_file(file.path(), error));
        CHECK(error.str().find("zmq.pubhashtxhwm: 0 is no limit at all in libzmq") != std::string::npos);
    }
}

TEST_CASE("zmq addresses are tcp://host:port with a numeric host", "[zmq configuration]") {
    auto const plan = [](std::string const& address) {
        node::zmq_settings settings;
        settings.pubhashblock = address;
        auto planned = endpoints(settings);
        REQUIRE(planned);
        REQUIRE(planned->size() == 1);
        return planned->front();
    };
    auto const any = plan("tcp://*:28332");
    CHECK(any.host == "0.0.0.0");
    CHECK(any.port == 28332);
    CHECK(any.address == "tcp://*:28332");
    auto const loopback = plan("tcp://127.0.0.1:0");
    CHECK(loopback.host == "127.0.0.1");
    CHECK(loopback.port == 0);
    auto const six = plan("tcp://[::1]:65535");
    CHECK(six.host == "::1");
    CHECK(six.port == 65535);

    auto const refused = [](std::string_view address, std::string_view why) {
        CAPTURE(address);
        auto const refusal = refusal_for(address);
        CHECK(refusal.find(std::string{"zmq.pubhashblock: '"} + std::string{address} + "' " + std::string{why})
            == 0);
        CHECK(refusal.ends_with("an address looks like tcp://127.0.0.1:28332."));
    };
    refused("ipc:///tmp/kth", "is not a tcp:// address");
    refused("TCP://127.0.0.1:1", "is not a tcp:// address");
    refused("127.0.0.1:28332", "is not a tcp:// address");
    refused("tcp://127.0.0.1", "has no port");
    // libzmq takes host names and network interfaces; this node does not.
    refused("tcp://localhost:28332", "does not name a host");
    refused("tcp://eth0:28332", "does not name a host");
    refused("tcp://:28332", "does not name a host");
    refused("tcp://::1:28332", "does not name a host");
    refused("tcp://[127.0.0.1]:28332", "does not name a host");
    refused("tcp://127.0.0.1:65536", "does not end in a port");
    refused("tcp://127.0.0.1:-1", "does not end in a port");
    refused("tcp://127.0.0.1:", "does not end in a port");
    refused("tcp://127.0.0.1:*", "does not end in a port");
    refused("tcp://127.0.0.1:2833x", "does not end in a port");
}

TEST_CASE("zmq topics on one address share one endpoint", "[zmq configuration]") {
    node::zmq_settings settings;
    settings.pubrawtx = "tcp://127.0.0.1:28332";
    settings.pubhashblock = "tcp://127.0.0.1:28332";
    settings.pubhashtx = "tcp://127.0.0.1:28333";
    settings.pubrawblock = "tcp://127.0.0.1:28332";

    // In BCHN's order, whatever order the settings were given in.
    auto const listed = notifications(settings);
    REQUIRE(listed.size() == 4);
    CHECK(listed[0].kind == topic::hashblock);
    CHECK(listed[1].kind == topic::hashtx);
    CHECK(listed[2].kind == topic::rawblock);
    CHECK(listed[3].kind == topic::rawtx);

    auto const planned = endpoints(settings);
    REQUIRE(planned);
    REQUIRE(planned->size() == 2);
    CHECK((*planned)[0].address == "tcp://127.0.0.1:28332");
    CHECK((*planned)[0].topics == std::vector<topic>{topic::hashblock, topic::rawblock, topic::rawtx});
    CHECK((*planned)[1].address == "tcp://127.0.0.1:28333");
    CHECK((*planned)[1].topics == std::vector<topic>{topic::hashtx});

    // One address has one high water mark.
    settings.pubrawtxhwm = 999;
    CHECK(node::zmq_refusal(settings) == "zmq.pubhashblockhwm (1000) and zmq.pubrawtxhwm (999) "
        "differ, and both topics are published on tcp://127.0.0.1:28332: one address has one "
        "high water mark.");
    settings.pubhashblockhwm = 999;
    settings.pubrawblockhwm = 999;
    REQUIRE(endpoints(settings));
    CHECK(endpoints(settings)->front().hwm == 999u);

    // The same address written another way is another address, as in BCHN,
    // where each is bound on its own.
    settings.pubhashtx = "tcp://127.0.0.1:028332";
    REQUIRE(endpoints(settings));
    CHECK(endpoints(settings)->size() == 2);
}

TEST_CASE("zmq high water marks of zero and one", "[zmq configuration]") {
    node::zmq_settings settings;
    settings.pubrawblock = "tcp://127.0.0.1:0";
    settings.pubrawblockhwm = 0;
    CHECK(node::zmq_refusal(settings) == "zmq.pubrawblockhwm: 0 is no limit at all in libzmq; "
        "give the number of messages to queue for a subscriber (default 1000).");
    settings.pubrawblockhwm = 1;
    CHECK(node::zmq_refusal(settings).empty());
    // A high water mark of a topic without an address is not read.
    settings.pubhashtxhwm = 0;
    CHECK(node::zmq_refusal(settings).empty());
}

#if defined(KTH_WITH_RPC)
TEST_CASE("getzmqnotifications lists each topic with an address", "[zmq configuration][rpc]") {
    node::zmq_settings settings;
    CHECK(render_notifications(settings) == "[]");

    settings.pubrawtx = "tcp://127.0.0.1:28333";
    settings.pubhashblock = "tcp://*:28332";
    settings.pubhashblockhwm = 10;
    CHECK(render_notifications(settings) ==
        R"([{"type":"pubhashblock","address":"tcp://*:28332","hwm":10},)"
        R"({"type":"pubrawtx","address":"tcp://127.0.0.1:28333","hwm":1000}])");
}

TEST_CASE("getzmqnotifications takes no arguments", "[zmq configuration][rpc]") {
    test::chain_fixture fixture("zmq_rpc");
    REQUIRE(fixture.created());
    REQUIRE(fixture.start());
    node::mining::job_store jobs(1, 60);
    node::rpc::method_context context{fixture.chain(), jobs};
    node::zmq_settings settings;
    settings.pubhashtx = "tcp://127.0.0.1:28332";
    node::rpc::dispatcher dispatcher;
    add_rpc_methods(dispatcher, settings);
    node::rpc::register_builtin_methods(dispatcher);
    REQUIRE(dispatcher.has("getzmqnotifications"));

    auto request = [&](std::string_view params) {
        ::asio::io_context io;
        auto const body = params.empty()
            ? std::string(R"({"method":"getzmqnotifications","id":3})")
            : std::string(R"({"method":"getzmqnotifications","params":)") + std::string(params) + R"(,"id":3})";
        auto result = ::asio::co_spawn(io, dispatcher.handle(context, body), ::asio::use_future);
        io.run();
        return result.get();
    };

    auto const expected = node::rpc::build_success("3",
        R"([{"type":"pubhashtx","address":"tcp://127.0.0.1:28332","hwm":1000}])");
    CHECK(request("") == expected);
    CHECK(request("[]") == expected);
    // Fixed when registered: the settings are read once, before the server starts.
    settings.pubhashtx.clear();
    CHECK(request("[ ]") == expected);
    for (auto const params : {"[1]", "[null]", "[[]]", "{}", "null", R"("x")"}) {
        CAPTURE(params);
        CHECK(request(params) == node::rpc::build_error("3", -32602,
            "getzmqnotifications takes no arguments"));
    }
    // help lists it with the built-in methods.
    CHECK(request("").find("pubhashtx") != std::string::npos);
    auto const help = [&] {
        ::asio::io_context io;
        auto result = ::asio::co_spawn(io,
            dispatcher.handle(context, R"({"method":"help","id":4})"), ::asio::use_future);
        io.run();
        return result.get();
    }();
    CHECK(help.find("getzmqnotifications") != std::string::npos);
}
#endif
