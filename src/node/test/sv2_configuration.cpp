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

    config_file file("sv2", "sv2.enabled=true\nsv2.bind=127.0.0.2\nsv2.port=0");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    CHECK(from_file.configured.sv2.enabled);
    CHECK(from_file.configured.sv2.bind == "127.0.0.2");
    CHECK(from_file.configured.sv2.port == 0u);

    node::configuration const copied(from_file.configured);
    CHECK(copied.sv2.enabled);
    CHECK(copied.sv2.bind == "127.0.0.2");
    CHECK(copied.sv2.port == 0u);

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

TEST_CASE("sv2 certificate signing is a command line option with a key", "[configuration tests][parser][sv2 noise]") {
    auto const key = std::string(64, 'a');
    node::parser signing(domain::config::network::regtest);
    char const* argv[]{"kth", "--network", "regtest", "--sv2-sign-certificate", key.c_str()};
    std::ostringstream error;
    auto const parsed = signing.parse(5, argv, error);
    INFO(error.str());
    REQUIRE(parsed);
    CHECK(signing.configured.sv2_sign_certificate == key);

    // An empty key is refused, not taken as no command, which would start
    // the node instead of signing.
    node::parser empty(domain::config::network::regtest);
    char const* empty_argv[]{"kth", "--network", "regtest", "--sv2-sign-certificate", ""};
    std::ostringstream empty_error;
    CHECK_FALSE(empty.parse(5, empty_argv, empty_error));
    CHECK(empty_error.str().find("names the static public key to sign") != std::string::npos);

    // From a settings file it would turn every start into a signing run: the
    // file is refused, as a file and as --config.
    config_file file("sv2_sign", "sv2-sign-certificate=" + key);
    node::parser from_file(domain::config::network::regtest);
    std::ostringstream file_error;
    CHECK_FALSE(from_file.parse_from_file(file.path(), file_error));
    CHECK(file_error.str().find("sv2-sign-certificate") != std::string::npos);
    CHECK(from_file.configured.sv2_sign_certificate.empty());

    auto const path = file.path().string();
    node::parser with_config(domain::config::network::regtest);
    char const* config_argv[]{"kth", "--network", "regtest", "--config", path.c_str()};
    std::ostringstream config_error;
    CHECK_FALSE(with_config.parse(5, config_argv, config_error));
    CHECK(config_error.str().find("sv2-sign-certificate") != std::string::npos);
    CHECK(with_config.configured.sv2_sign_certificate.empty());

    // Nor is it written out among the settings: no line for it and not the
    // key. Its name alone is there, in the descriptions of sv2.certificate
    // and sv2.certificate_lifetime.
    auto const settings = signing.settings_text();
    CHECK(settings.find(key) == std::string::npos);
    CHECK_FALSE(settings.starts_with("sv2-sign-certificate"));
    CHECK(settings.find("\nsv2-sign-certificate") == std::string::npos);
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
        "--sv2.jd.user_identity", "account.worker", "--sv2.jd.mode", "full-template",
        "--sv2.jd.response_timeout_seconds", "12"};
    std::ostringstream error;
    REQUIRE(parser.parse(18, argv, error));
    auto const& selected = parser.configured.sv2.jd;
    CHECK(selected.enabled);
    CHECK(selected.mining_address == "pool.example:3333");
    CHECK(selected.mining_authority_public_key == "pool-pin");
    CHECK(selected.jds_address == "[::1]:3334");
    CHECK(selected.jds_authority_public_key == "jds-pin");
    CHECK(selected.user_identity == "account.worker");
    CHECK(selected.mode == "full-template");
    CHECK(selected.response_timeout_seconds == 12u);

    config_file file("sv2_jd", "sv2.jd.enabled=true\nsv2.jd.mining_address=pool.example:4444\n"
        "sv2.jd.mining_authority_public_key=configured-pool-pin\nsv2.jd.jds_address=jds.example:4445\n"
        "sv2.jd.jds_authority_public_key=configured-jds-pin\nsv2.jd.user_identity=configured-worker\n"
        "sv2.jd.mode=full-template\nsv2.jd.response_timeout_seconds=19");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    node::configuration const copied(from_file.configured);
    CHECK(copied.sv2.jd.enabled);
    CHECK(copied.sv2.jd.mining_address == "pool.example:4444");
    CHECK(copied.sv2.jd.mining_authority_public_key == "configured-pool-pin");
    CHECK(copied.sv2.jd.jds_address == "jds.example:4445");
    CHECK(copied.sv2.jd.jds_authority_public_key == "configured-jds-pin");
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

TEST_CASE("sv2 JD failover parser preserves typed priority config copying and CLI overrides", "[configuration tests][parser][sv2 jd]") {
    std::string const first = "z-pool.example:3333|pool-key|[::1]:3334|jds-key|first.worker|full-template";
    std::string const second = "a-pool.example:4444|backup-key|jds.example:4445|backup-jds-key|second.worker|coinbase-only";
    node::parser parser(domain::config::network::mainnet);
    char const* argv[]{"kth", "--network", "regtest", "--sv2.jd.upstream", first.c_str(),
        "--sv2.jd.upstream", second.c_str(), "--sv2.jd.retry_initial_seconds", "2",
        "--sv2.jd.retry_max_seconds", "60", "--sv2.jd.authority_hold_seconds", "300",
        "--sv2.jd.recovery_hold_seconds", "3", "--sv2.jd.probe_interval_seconds", "4",
        "--sv2.jd.max_latency_milliseconds", "250", "--sv2.jd.max_stale_percent", "25",
        "--sv2.jd.max_reject_percent", "15", "--sv2.jd.health_window", "40"};
    std::ostringstream error;
    REQUIRE(parser.parse(static_cast<int>(sizeof(argv) / sizeof(argv[0])), argv, error));
    auto const& selected = parser.configured.sv2.jd;
    REQUIRE(selected.upstreams.size() == 2);
    CHECK(selected.upstreams[0] == first);
    CHECK(selected.upstreams[1] == second);
    CHECK(selected.retry_initial_seconds == 2);
    CHECK(selected.retry_max_seconds == 60);
    CHECK(selected.authority_hold_seconds == 300);
    CHECK(selected.recovery_hold_seconds == 3);
    CHECK(selected.probe_interval_seconds == 4);
    CHECK(selected.max_latency_milliseconds == 250);
    CHECK(selected.max_stale_percent == 25);
    CHECK(selected.max_reject_percent == 15);
    CHECK(selected.health_window == 40);

    config_file file("sv2_jd_failover", "sv2.jd.upstream=\"" + first + "\"\nsv2.jd.retry_initial_seconds=7\n"
        "sv2.jd.upstream=\"" + second + "\"\nsv2.jd.retry_max_seconds=70\n"
        "sv2.jd.authority_hold_seconds=600\nsv2.jd.recovery_hold_seconds=9\n"
        "sv2.jd.probe_interval_seconds=8\nsv2.jd.max_latency_milliseconds=900\n"
        "sv2.jd.max_stale_percent=30\nsv2.jd.max_reject_percent=40\nsv2.jd.health_window=50");
    node::parser from_file(domain::config::network::regtest);
    REQUIRE(from_file.parse_from_file(file.path(), error));
    node::configuration const copied(from_file.configured);
    CHECK(copied.sv2.jd.upstreams == selected.upstreams);
    CHECK(copied.sv2.jd.retry_initial_seconds == 7);
    CHECK(copied.sv2.jd.retry_max_seconds == 70);
    CHECK(copied.sv2.jd.authority_hold_seconds == 600);
    CHECK(copied.sv2.jd.recovery_hold_seconds == 9);
    CHECK(copied.sv2.jd.probe_interval_seconds == 8);
    CHECK(copied.sv2.jd.max_latency_milliseconds == 900);
    CHECK(copied.sv2.jd.max_stale_percent == 30);
    CHECK(copied.sv2.jd.max_reject_percent == 40);
    CHECK(copied.sv2.jd.health_window == 50);

    auto const path = file.path().string();
    node::parser overridden(domain::config::network::mainnet);
    char const* overrides[]{"kth", "--network", "regtest", "--config", path.c_str(),
        "--sv2.jd.upstream", second.c_str(), "--sv2.jd.upstream", first.c_str(),
        "--sv2.jd.health_window", "12"};
    REQUIRE(overridden.parse(11, overrides, error));
    REQUIRE(overridden.configured.sv2.jd.upstreams.size() == 2);
    CHECK(overridden.configured.sv2.jd.upstreams[0] == second);
    CHECK(overridden.configured.sv2.jd.upstreams[1] == first);
    CHECK(overridden.configured.sv2.jd.health_window == 12);
    CHECK(overridden.configured.sv2.jd.retry_initial_seconds == 7);

    config_file array_file("sv2_jd_failover_array", "sv2.jd.upstream=[\"" + second
        + "\", \"" + first + "\"]");
    node::parser array_parser(domain::config::network::regtest);
    REQUIRE(array_parser.parse_from_file(array_file.path(), error));
    CHECK(array_parser.configured.sv2.jd.upstreams == overridden.configured.sv2.jd.upstreams);

    config_file duplicate_scalar("sv2_jd_duplicate_scalar",
        "sv2.jd.health_window=20\nsv2.jd.health_window=30");
    node::parser strict_parser(domain::config::network::regtest);
    CHECK_FALSE(strict_parser.parse_from_file(duplicate_scalar.path(), error));
}

TEST_CASE("sv2 JD failover parser refuses malformed unsigned thresholds", "[configuration tests][parser][sv2 jd]") {
    for (auto const* option : {"--sv2.jd.retry_initial_seconds", "--sv2.jd.retry_max_seconds",
        "--sv2.jd.authority_hold_seconds", "--sv2.jd.recovery_hold_seconds", "--sv2.jd.probe_interval_seconds",
        "--sv2.jd.max_latency_milliseconds", "--sv2.jd.max_stale_percent", "--sv2.jd.max_reject_percent",
        "--sv2.jd.health_window"}) {
        INFO(option);
        for (auto const* value : {"-1", "4294967296", "invalid"}) {
            node::parser parser(domain::config::network::regtest);
            std::ostringstream error;
            char const* argv[]{"kth", option, value};
            CHECK_FALSE(parser.parse(3, argv, error));
        }
    }
}
