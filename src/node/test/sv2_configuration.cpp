// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test_helpers.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <kth/node.hpp>

using namespace kth;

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

} // namespace

TEST_CASE("sv2 listener settings survive network selection and config loading", "[configuration tests][parser][sv2 template_provider]") {
    node::parser parser(domain::config::network::mainnet);
    char const* argv[]{"kth", "--network", "regtest", "--sv2.enabled=true",
        "--sv2.bind", "::1", "--sv2.port", "18442"};
    std::ostringstream error;
    REQUIRE(parser.parse(8, argv, error));
    CHECK(parser.configured.sv2.enabled);
    CHECK(parser.configured.sv2.bind == "::1");
    CHECK(parser.configured.sv2.port == 18442u);
    // Serving Bitcoin Cash is the default (CHIP-2026-12).
    CHECK_FALSE(parser.configured.sv2.backward_compatible);

    config_file file("sv2", "sv2.enabled=true\nsv2.bind=127.0.0.2\nsv2.port=0\nsv2.backward_compatible=true");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    CHECK(from_file.configured.sv2.enabled);
    CHECK(from_file.configured.sv2.bind == "127.0.0.2");
    CHECK(from_file.configured.sv2.port == 0u);
    CHECK(from_file.configured.sv2.backward_compatible);

    node::configuration const copied(from_file.configured);
    CHECK(copied.sv2.enabled);
    CHECK(copied.sv2.bind == "127.0.0.2");
    CHECK(copied.sv2.port == 0u);
    CHECK(copied.sv2.backward_compatible);

    auto const path = file.path().string();
    node::parser overridden(domain::config::network::mainnet);
    // Neither value below is a default: the bind address can only have come
    // from the file, and the port only from the command line.
    char const* override_argv[]{"kth", "--network", "regtest", "--config", path.c_str(),
        "--sv2.port", "18443"};
    REQUIRE(overridden.parse(7, override_argv, error));
    CHECK(overridden.configured.sv2.enabled);
    CHECK(overridden.configured.sv2.bind == "127.0.0.2");
    CHECK(overridden.configured.sv2.port == 18443u);
}

TEST_CASE("sv2 Noise settings parse and default to plaintext", "[configuration tests][parser][sv2 noise]") {
    node::parser defaults(domain::config::network::regtest);
    char const* none[]{"kth", "--network", "regtest", "--sv2.enabled=true"};
    std::ostringstream error;
    REQUIRE(defaults.parse(4, none, error));
    // Plaintext stays the default, as it was before Noise.
    CHECK_FALSE(defaults.configured.sv2.noise);
    CHECK(defaults.configured.sv2.static_key_file.empty());
    CHECK(defaults.configured.sv2.authority_key_file.empty());
    CHECK(defaults.configured.sv2.certificate_file.empty());
    CHECK(defaults.configured.sv2.certificate_validity_seconds == 2592000u);

    config_file file("sv2_noise", "sv2.enabled=true\nsv2.noise=true\n"
        "sv2.static_key_file=keys/provider.key\nsv2.authority_key_file=/secure/authority.key\n"
        "sv2.authority_public_key=9bXiEd8boQVhq7WddEcERUL5tyyJVFYdU8th3HfbNXK3Yw6GRXh\n"
        "sv2.certificate_validity_seconds=86400");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    auto const& sv2 = from_file.configured.sv2;
    CHECK(sv2.noise);
    CHECK(sv2.static_key_file == "keys/provider.key");
    CHECK(sv2.authority_key_file == "/secure/authority.key");
    CHECK(sv2.authority_public_key == "9bXiEd8boQVhq7WddEcERUL5tyyJVFYdU8th3HfbNXK3Yw6GRXh");
    CHECK(sv2.certificate_validity_seconds == 86400u);

    node::parser offline(domain::config::network::regtest);
    char const* argv[]{"kth", "--network", "regtest", "--sv2.enabled=true", "--sv2.noise=true",
        "--sv2.certificate_file", "provider.cert",
        "--sv2.authority_public_key", "9bXiEd8boQVhq7WddEcERUL5tyyJVFYdU8th3HfbNXK3Yw6GRXh"};
    INFO(error.str());
    REQUIRE(offline.parse(9, argv, error));
    CHECK(offline.configured.sv2.certificate_file == "provider.cert");
}

TEST_CASE("sv2 Noise settings that need no file are refused by the parser", "[configuration tests][parser][sv2 noise]") {
    // Refused before the node starts anything: no database, no key file.
    struct refusal {
        std::vector<std::string> settings;
        char const* reason;
    };
    std::vector<refusal> const refusals{
        {{"sv2.authority_public_key=not-an-authority-key"}, "sv2.authority_public_key is"},
        {{"sv2.certificate_validity_seconds=0"}, "sv2.certificate_validity_seconds must be positive"},
        {{"sv2.certificate_file=provider.cert"}, "sv2.certificate_file needs sv2.authority_public_key"},
    };
    for (auto const& refused : refusals) {
        CAPTURE(refused.settings.front());
        std::vector<std::string> args{"kth", "--network", "regtest", "--sv2.enabled=true",
            "--sv2.noise=true"};
        for (auto const& setting : refused.settings) args.push_back("--" + setting);
        std::vector<char const*> argv;
        for (auto const& arg : args) argv.push_back(arg.c_str());
        node::parser parser(domain::config::network::regtest);
        std::ostringstream error;
        CHECK_FALSE(parser.parse(int(argv.size()), argv.data(), error));
        CHECK(error.str().find(refused.reason) != std::string::npos);

        std::string text = "sv2.enabled=true\nsv2.noise=true\n";
        for (auto const& setting : refused.settings) text += setting + "\n";
        config_file file("sv2_noise_refused", text);
        node::parser from_file(domain::config::network::regtest);
        std::ostringstream file_error;
        CHECK_FALSE(from_file.parse_from_file(file.path(), file_error));
        CHECK(file_error.str().find(refused.reason) != std::string::npos);

        // Without Noise, or with the provider off, they are not read.
        for (auto const* off : {"sv2.enabled=true\nsv2.noise=false\n",
                                "sv2.enabled=false\nsv2.noise=true\n"}) {
            std::string unread_text = off;
            for (auto const& setting : refused.settings) unread_text += setting + "\n";
            config_file unread("sv2_noise_unread", unread_text);
            node::parser plain(domain::config::network::regtest);
            std::ostringstream plain_error;
            CHECK(plain.parse_from_file(unread.path(), plain_error));
        }
    }
}

TEST_CASE("sv2 mining settings survive network selection config and overrides", "[configuration tests][parser][sv2 mining]") {
    node::parser parser(domain::config::network::mainnet);
    char const* argv[]{"kth", "--network", "regtest", "--sv2.enabled=true",
        "--sv2.mining.enabled=true", "--sv2.mining.address", "bchreg:payout"};
    std::ostringstream error;
    REQUIRE(parser.parse(7, argv, error));
    CHECK(parser.configured.sv2.enabled);
    CHECK(parser.configured.sv2.mining.enabled);
    CHECK(parser.configured.sv2.mining.address == "bchreg:payout");

    config_file file("sv2_mining", "sv2.enabled=true\nsv2.mining.enabled=true\n"
        "sv2.mining.address=bchreg:configured\nsv2.mining.open_channel_timeout_seconds=30");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    CHECK(from_file.configured.sv2.mining.enabled);
    CHECK(from_file.configured.sv2.mining.address == "bchreg:configured");
    CHECK(from_file.configured.sv2.mining.open_channel_timeout_seconds == 30u);
    node::configuration const copied(from_file.configured);
    CHECK(copied.sv2.mining.enabled);
    CHECK(copied.sv2.mining.address == "bchreg:configured");
    CHECK(copied.sv2.mining.open_channel_timeout_seconds == 30u);

    auto const path = file.path().string();
    node::parser overridden(domain::config::network::mainnet);
    char const* override_argv[]{"kth", "--network", "regtest", "--config", path.c_str(),
        "--sv2.mining.enabled=false", "--sv2.mining.address", "bchreg:selected",
        "--sv2.mining.open_channel_timeout_seconds", "45"};
    REQUIRE(overridden.parse(10, override_argv, error));
    CHECK_FALSE(overridden.configured.sv2.mining.enabled);
    CHECK(overridden.configured.sv2.mining.address == "bchreg:selected");
    CHECK(overridden.configured.sv2.mining.open_channel_timeout_seconds == 45u);
}

TEST_CASE("sv2 mining enable option rejects an invalid boolean", "[configuration tests][parser][sv2 mining]") {
    node::parser parser(domain::config::network::regtest);
    std::ostringstream error;
    char const* argv[]{"kth", "--sv2.mining.enabled=invalid"};
    CHECK_FALSE(parser.parse(2, argv, error));
}

TEST_CASE("sv2 JD settings survive network selection config copying and command line overrides", "[configuration tests][parser][sv2 jd]") {
    node::parser parser(domain::config::network::mainnet);
    char const* argv[]{"kth", "--network", "regtest", "--sv2.jd.enabled=true",
        "--sv2.jd.mining_address", "pool.example:3333",
        "--sv2.jd.mining_authority_public_key", "pool-pin",
        "--sv2.jd.jds_address", "[::1]:3334",
        "--sv2.jd.jds_authority_public_key", "jds-pin",
        "--sv2.jd.verify_address", "verify.example:3335",
        "--sv2.jd.verify_authority_public_key", "verify-pin",
        "--sv2.jd.user_identity", "account.worker", "--sv2.jd.mode", "full-template",
        "--sv2.jd.response_timeout_seconds", "12"};
    std::ostringstream error;
    REQUIRE(parser.parse(22, argv, error));
    auto const& selected = parser.configured.sv2.jd;
    CHECK(selected.enabled);
    CHECK(selected.mining_address == "pool.example:3333");
    CHECK(selected.mining_authority_public_key == "pool-pin");
    CHECK(selected.jds_address == "[::1]:3334");
    CHECK(selected.jds_authority_public_key == "jds-pin");
    CHECK(selected.verify_address == "verify.example:3335");
    CHECK(selected.verify_authority_public_key == "verify-pin");
    CHECK(selected.user_identity == "account.worker");
    CHECK(selected.mode == "full-template");
    CHECK(selected.response_timeout_seconds == 12u);

    config_file file("sv2_jd", "sv2.jd.enabled=true\nsv2.jd.mining_address=pool.example:4444\n"
        "sv2.jd.mining_authority_public_key=configured-pool-pin\nsv2.jd.jds_address=jds.example:4445\n"
        "sv2.jd.jds_authority_public_key=configured-jds-pin\nsv2.jd.verify_address=verify.example:4446\n"
        "sv2.jd.verify_authority_public_key=configured-verify-pin\nsv2.jd.user_identity=configured-worker\n"
        "sv2.jd.mode=full-template\nsv2.jd.response_timeout_seconds=19");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    node::configuration const copied(from_file.configured);
    CHECK(copied.sv2.jd.enabled);
    CHECK(copied.sv2.jd.mining_address == "pool.example:4444");
    CHECK(copied.sv2.jd.mining_authority_public_key == "configured-pool-pin");
    CHECK(copied.sv2.jd.jds_address == "jds.example:4445");
    CHECK(copied.sv2.jd.jds_authority_public_key == "configured-jds-pin");
    CHECK(copied.sv2.jd.verify_address == "verify.example:4446");
    CHECK(copied.sv2.jd.verify_authority_public_key == "configured-verify-pin");
    CHECK(copied.sv2.jd.user_identity == "configured-worker");
    CHECK(copied.sv2.jd.mode == "full-template");
    CHECK(copied.sv2.jd.response_timeout_seconds == 19u);

    auto const path = file.path().string();
    node::parser overridden(domain::config::network::mainnet);
    char const* overrides[]{"kth", "--network", "regtest", "--config", path.c_str(),
        "--sv2.jd.enabled=false", "--sv2.jd.mode", "coinbase-only",
        "--sv2.jd.user_identity", "selected-worker"};
    REQUIRE(overridden.parse(10, overrides, error));
    CHECK_FALSE(overridden.configured.sv2.jd.enabled);
    CHECK(overridden.configured.sv2.jd.mode == "coinbase-only");
    CHECK(overridden.configured.sv2.jd.user_identity == "selected-worker");
    CHECK(overridden.configured.sv2.jd.mining_address == "pool.example:4444");
    CHECK(overridden.configured.sv2.jd.response_timeout_seconds == 19u);

    node::parser defaulted(domain::config::network::mainnet);
    char const* enabled_only[]{"kth", "--network", "regtest", "--sv2.jd.enabled=true"};
    REQUIRE(defaulted.parse(4, enabled_only, error));
    CHECK(defaulted.configured.sv2.jd.mode == "coinbase-only");
}

TEST_CASE("sv2 JD parser refuses malformed enable and deadline values", "[configuration tests][parser][sv2 jd]") {
    node::parser enabled(domain::config::network::regtest);
    std::ostringstream error;
    char const* invalid_bool[]{"kth", "--sv2.jd.enabled=invalid"};
    CHECK_FALSE(enabled.parse(2, invalid_bool, error));
    for (auto const* value : {"-1", "4294967296", "invalid"}) {
        node::parser timeout(domain::config::network::regtest);
        char const* argv[]{"kth", "--sv2.jd.response_timeout_seconds", value};
        CHECK_FALSE(timeout.parse(3, argv, error));
    }
}
