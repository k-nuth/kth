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
