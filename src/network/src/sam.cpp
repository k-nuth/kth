// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kth/network/sam.hpp>

#include <algorithm>
#include <array>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel_select.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/strand.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <boost/smart_ptr/atomic_shared_ptr.hpp>
#include <boost/smart_ptr/make_shared.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <spdlog/spdlog.h>

#include <kth/infrastructure/formats/base_16.hpp>
#include <kth/infrastructure/formats/base_64.hpp>
#include <kth/infrastructure/math/hash.hpp>
#include <kth/infrastructure/utility/platform_timer.hpp>
#include <kth/infrastructure/utility/pseudo_random.hpp>

namespace kth::network {

// The control socket of a session. Nothing but the bridge writes on it, and no
// stream follows its replies, so it is read in blocks: the bytes past one line
// wait in `pending` for the next. Outside the anonymous namespace, as the
// state of a session holds one.
struct sam_control_socket {
    ::asio::ip::tcp::socket socket;
    std::string pending;

    ~sam_control_socket() {
        pseudo_random::wipe(pending);
    }
};

namespace {

// Every exchange reports its failure as a value, and nothing here throws. A
// reply the bridge should not have sent is error::bad_stream; a reply whose
// RESULT is not OK is error::operation_failed.

using socket_type = ::asio::ip::tcp::socket;
using control_socket = sam_control_socket;
using authority = infrastructure::config::authority;
using fields = boost::unordered_flat_map<std::string, std::string>;
// A channel that only wakes: nothing is read from what it carries.
using doorbell = ::asio::experimental::select_channel<std::monostate>;

// The longest line taken from the bridge. A reply that carries a private
// destination is about a kilobyte.
constexpr size_t max_line_size = 65536;

// The secrets that pass through here are the private destination and the
// lines and commands that carry it: each is wiped once it is no longer needed.
void wipe(fields& reply) {
    for (auto& entry : reply) {
        pseudo_random::wipe(entry.second);
    }
}

bool printable(std::string_view line) {
    return std::ranges::all_of(line, [](char c) { return c >= 0x20 && c <= 0x7e; });
}

// A destination in the base64 of I2P ('-' and '~' for '+' and '/'), in its one
// canonical form.
std::expected<data_chunk, code> decode_destination(std::string const& text) {
    auto base64 = text;
    for (auto& c : base64) {
        if (c == '-') {
            c = '+';
        } else if (c == '~') {
            c = '/';
        } else if ( ! ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '=')) {
            pseudo_random::wipe(base64);
            return std::unexpected(error::bad_stream);
        }
    }
    auto bytes = decode_base64(base64);
    auto again = bytes ? encode_base64(*bytes) : std::string{};
    bool const canonical = bytes && again == base64;
    pseudo_random::wipe(base64);
    pseudo_random::wipe(again);
    if ( ! canonical) {
        if (bytes) {
            pseudo_random::wipe(*bytes);
        }
        return std::unexpected(error::bad_stream);
    }
    return std::move(*bytes);
}

// The I2P address of a destination: the SHA-256 of its public part, which is
// 387 bytes and the certificate whose length ends them. A public destination
// is that and nothing more; a private one carries its keys after it.
std::expected<authority, code> destination_address(data_chunk const& bytes, bool private_key) {
    if (bytes.size() < 387) {
        return std::unexpected(error::bad_stream);
    }
    auto const size = size_t(387) + (size_t(bytes[385]) << 8) + size_t(bytes[386]);
    if (size > bytes.size() || (private_key ? size == bytes.size() : size != bytes.size())) {
        return std::unexpected(error::bad_stream);
    }
    auto const hash = sha256_hash(byte_span(bytes.data(), size));
    return authority(infrastructure::message::network_address(0, 0,
        infrastructure::message::address_network::i2p, hash, 0));
}

std::expected<authority, code> address_of(std::string const& destination, bool private_key) {
    auto bytes = decode_destination(destination);
    if ( ! bytes) {
        return std::unexpected(bytes.error());
    }
    auto address = destination_address(*bytes, private_key);
    pseudo_random::wipe(*bytes);
    return address;
}

// A reply: the prefix, then KEY=VALUE pairs separated by single spaces, where
// a value may be quoted. A key given twice, a pair without a key and an
// unterminated quote are refused.
std::expected<fields, code> parse_reply(std::string const& line, std::string_view prefix) {
    if ( ! line.starts_with(prefix) || line.size() <= prefix.size() || line[prefix.size()] != ' ') {
        return std::unexpected(error::bad_stream);
    }
    fields values;
    auto const refuse = [&values] {
        wipe(values);
        return std::unexpected(error::bad_stream);
    };
    size_t pos = prefix.size() + 1;
    while (pos < line.size()) {
        auto const equal = line.find('=', pos);
        auto const space = line.find(' ', pos);
        if (equal == std::string::npos || equal == pos || (space != std::string::npos && space < equal)) {
            return refuse();
        }
        auto const key = line.substr(pos, equal - pos);
        pos = equal + 1;
        std::string value;
        if (pos < line.size() && line[pos] == '"') {
            auto const end = line.find('"', ++pos);
            if (end == std::string::npos) {
                return refuse();
            }
            value = line.substr(pos, end - pos);
            pos = end + 1;
        } else {
            auto const end = line.find(' ', pos);
            value = line.substr(pos, end == std::string::npos ? end : end - pos);
            pos = end == std::string::npos ? line.size() : end;
        }
        if ( ! values.emplace(key, std::move(value)).second) {
            return refuse();
        }
        if (pos < line.size() && line[pos++] != ' ') {
            return refuse();
        }
    }
    return values;
}

// The RESULT of a reply, empty when it has none.
std::string_view result_of(fields const& reply) {
    auto const result = reply.find("RESULT");
    return result == reply.end() ? std::string_view{} : std::string_view(result->second);
}

// A reply must carry RESULT=OK. One with no RESULT is malformed.
std::expected<void, code> require_ok(fields const& reply) {
    auto const result = result_of(reply);
    if (result.empty()) {
        return std::unexpected(error::bad_stream);
    }
    if (result != "OK") {
        return std::unexpected(error::operation_failed);
    }
    return {};
}

// A field that must be there and not be empty, copied out.
std::expected<std::string, code> field(fields const& reply, std::string const& key) {
    auto const value = reply.find(key);
    if (value == reply.end() || value->second.empty()) {
        return std::unexpected(error::bad_stream);
    }
    return value->second;
}

// One line from a stream socket, a byte at a time: what follows the last line
// of the bridge on that socket belongs to the peer, so nothing past the
// newline is read. `line` is what was read of it already.
awaitable_expected<std::string> read_line(socket_type& stream, std::string line = {}) {
    while (line.size() < max_line_size) {
        char c{};
        auto const [ec, count] = co_await ::asio::async_read(stream, ::asio::buffer(&c, 1),
            ::asio::as_tuple(::asio::use_awaitable));
        if (ec) {
            co_return std::unexpected(error::boost_to_error_code(ec));
        }
        if (c == '\n') {
            co_return line;
        }
        if ( ! printable(std::string_view(&c, 1))) {
            co_return std::unexpected(error::bad_stream);
        }
        line.push_back(c);
    }
    co_return std::unexpected(error::bad_stream);
}

awaitable_expected<std::string> read_line(control_socket& control) {
    auto const [ec, size] = co_await ::asio::async_read_until(control.socket,
        ::asio::dynamic_buffer(control.pending, max_line_size), '\n',
        ::asio::as_tuple(::asio::use_awaitable));
    if (ec) {
        co_return std::unexpected(error::boost_to_error_code(ec));
    }
    std::string line(control.pending.data(), size - 1);
    // The line can hold the private destination: wiped where it was read.
    pseudo_random::wipe(std::span<char>(control.pending.data(), size));
    control.pending.erase(0, size);
    if ( ! printable(line)) {
        pseudo_random::wipe(line);
        co_return std::unexpected(error::bad_stream);
    }
    co_return line;
}

socket_type& socket_of(socket_type& stream) {
    return stream;
}

socket_type& socket_of(control_socket& control) {
    return control.socket;
}

// Sends a command and reads its reply, which must start with `prefix`.
template <typename Channel>
awaitable_expected<fields> request(Channel& channel, std::string command, std::string_view prefix) {
    command.push_back('\n');
    auto const [write_ec, written] = co_await ::asio::async_write(socket_of(channel),
        ::asio::buffer(command), ::asio::as_tuple(::asio::use_awaitable));
    pseudo_random::wipe(command);
    if (write_ec) {
        co_return std::unexpected(error::boost_to_error_code(write_ec));
    }
    auto line = co_await read_line(channel);
    if ( ! line) {
        co_return std::unexpected(line.error());
    }
    auto reply = parse_reply(*line, prefix);
    pseudo_random::wipe(*line);
    co_return reply;
}

template <typename Channel>
awaitable_expected<void> hello(Channel& channel) {
    auto reply = co_await request(channel, "HELLO VERSION MIN=3.1 MAX=3.1", "HELLO REPLY");
    if ( ! reply) {
        co_return std::unexpected(reply.error());
    }
    if (auto const ok = require_ok(*reply); ! ok) {
        co_return std::unexpected(ok.error());
    }
    auto const version = reply->find("VERSION");
    if (version == reply->end() || version->second != "3.1") {
        co_return std::unexpected(error::bad_stream);
    }
    co_return std::expected<void, code>{};
}

awaitable_expected<void> connect_to(socket_type& socket, ::asio::ip::tcp::endpoint const& bridge) {
    auto const [ec] = co_await socket.async_connect(bridge, ::asio::as_tuple(::asio::use_awaitable));
    if (ec) {
        co_return std::unexpected(error::boost_to_error_code(ec));
    }
    co_return std::expected<void, code>{};
}

// `operation` or the deadline, whichever ends first. Both run on the executor
// of the caller, which is the strand of the session: asio needs the two to
// complete without synchronisation between them.
template <typename T>
awaitable_expected<T> with_deadline(awaitable_expected<T> operation,
    std::chrono::steady_clock::duration timeout)
{
    auto const executor = co_await ::asio::this_coro::executor;
    kth::steady_timer timer(executor);
    timer.expires_after(timeout);
    using namespace ::asio::experimental::awaitable_operators;
    auto result = co_await (std::move(operation) ||
        timer.async_wait(::asio::as_tuple(::asio::use_awaitable)));
    if (result.index() == 0) {
        co_return std::get<0>(std::move(result));
    }
    // A timer that was cancelled did not expire.
    auto const [timer_ec] = std::get<1>(result);
    if (timer_ec) {
        co_return std::unexpected(error::boost_to_error_code(timer_ec));
    }
    co_return std::unexpected(error::channel_timeout);
}

kth::path temporary_key_file(kth::path const& file) {
    auto temporary = file;
    temporary += ".tmp";
    return temporary;
}

// The private destination saved in `file`, or none when there is no file. A
// file that is not a regular file, cannot be read or does not hold a private
// destination is refused, and never replaced.
std::expected<std::optional<std::string>, code> read_key(kth::path const& file) {
    std::error_code ec;
    auto const status = std::filesystem::symlink_status(file, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return std::optional<std::string>{};
    }
    if (ec || ! std::filesystem::is_regular_file(status)) {
        return std::unexpected(error::file_system);
    }
    std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace, ec);
    if (ec) {
        return std::unexpected(error::file_system);
    }
    std::ifstream input(file, std::ios::binary);
    std::string key;
    char c{};
    while (key.size() < max_line_size && input.get(c)) {
        key.push_back(c);
    }
    if ( ! input.eof() || key.empty() || ! address_of(key, true)) {
        pseudo_random::wipe(key);
        return std::unexpected(error::file_system);
    }
    return std::optional<std::string>(std::move(key));
}

// Saves a new private destination in `file`, where there is none. It is
// written to a temporary file next to it, created exclusively and restricted
// to its owner before anything is written, and linked into place only once
// written and closed: a failure leaves no partial key at `file`, and a key
// that is there is never replaced. On Windows the file takes the ACL of its
// directory, which must then be private to its owner (docs/i2p.md).
std::expected<void, code> save_key(kth::path const& file, std::string const& key) {
    auto const temporary = temporary_key_file(file);
    std::error_code ec;
    // What a process killed while writing left behind.
    std::filesystem::remove(temporary, ec);
    if (ec) {
        return std::unexpected(error::file_system);
    }
    bool written = false;
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::out | std::ios::noreplace);
        if ( ! output) {
            return std::unexpected(error::file_system);
        }
        std::filesystem::permissions(temporary,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace, ec);
        if ( ! ec) {
            output.write(key.data(), std::streamsize(key.size()));
            output.close();
            written = bool(output);
        }
    }
    if (written) {
        std::filesystem::create_hard_link(temporary, file, ec);
    }
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    if ( ! written || ec) {
        return std::unexpected(error::file_system);
    }
    return {};
}

} // namespace

std::expected<::asio::ip::tcp::endpoint, code> sam_bridge_endpoint(std::string_view bridge) {
    auto const parsed = authority::parse_from(bridge);
    if ( ! parsed || parsed->is_overlay() || parsed->port() == 0) {
        return std::unexpected(error::illegal_value);
    }
    // Parsing it as an authority takes numeric addresses only.
    auto const ip = parsed->asio_ip();
    std::error_code ec;
    auto const address = ::asio::ip::make_address(
        ip.is_v4_mapped() ? parsed->to_hostname() : ip.to_string(), ec);
    if (ec) {
        return std::unexpected(error::illegal_value);
    }
    return ::asio::ip::tcp::endpoint(address, parsed->port());
}

// Everything but `published` belongs to the strand: it is read and changed
// there only.
struct sam_session::state {
    state(::asio::any_io_executor executor, ::asio::ip::tcp::endpoint bridge_, kth::path file,
        bool incoming_, std::chrono::steady_clock::duration timeout_)
        : strand(::asio::make_strand(executor))
        , bridge(std::move(bridge_))
        , key_file(std::move(file))
        , incoming(incoming_)
        , timeout(timeout_)
        , retry(strand)
    {}

    ::asio::strand<::asio::any_io_executor> strand;
    ::asio::ip::tcp::endpoint const bridge;
    kth::path const key_file;
    bool const incoming;
    std::chrono::steady_clock::duration const timeout;

    bool started{false};
    bool stopped{false};
    // The session while it is up: its control socket and its id.
    std::shared_ptr<control_socket> control;
    std::string id;
    // The sockets of exchanges in flight, closed when the session goes.
    std::vector<std::weak_ptr<socket_type>> exchanges;
    kth::steady_timer retry;
    // Closed, and replaced, whenever the session comes up or stops.
    std::shared_ptr<doorbell> changed = std::make_shared<doorbell>(1);

    // The I2P address of the node while the session is up, none otherwise:
    // published here for ready() and local_address().
    boost::atomic_shared_ptr<authority const> published;

    // A socket for an exchange, on the pool rather than the strand: a stream
    // goes on to be a peer session of its own.
    std::shared_ptr<socket_type> exchange_socket() {
        auto socket = std::make_shared<socket_type>(strand.get_inner_executor());
        std::erase_if(exchanges, [](auto const& weak) { return weak.expired(); });
        exchanges.push_back(socket);
        return socket;
    }

    void ring() {
        std::exchange(changed, std::make_shared<doorbell>(1))->close();
    }

    void disconnect() {
        std::error_code ignored;
        if (control) {
            control->socket.close(ignored);
        }
        control.reset();
        id.clear();
        for (auto const& weak : exchanges) {
            if (auto const socket = weak.lock()) {
                socket->close(ignored);
            }
        }
        exchanges.clear();
        published.store(boost::shared_ptr<authority const>());
    }

    // The bridge said that the session `session_id` is gone (INVALID_ID):
    // its control socket is closed, so that run() makes a new one. A newer
    // session is left alone.
    void session_gone(std::string const& session_id) {
        if (control && id == session_id) {
            std::error_code ignored;
            control->socket.close(ignored);
        }
    }

    awaitable_expected<void> create() {
        auto const made = std::make_shared<control_socket>(socket_type(strand.get_inner_executor()));
        // Closed, as the exchanges are, if the session stops meanwhile.
        exchanges.push_back(std::shared_ptr<socket_type>(made, &made->socket));
        if (auto const connected = co_await connect_to(made->socket, bridge); ! connected) {
            co_return std::unexpected(connected.error());
        }
        if (auto const greeted = co_await hello(*made); ! greeted) {
            co_return std::unexpected(greeted.error());
        }
        std::optional<std::string> key;
        if (incoming) {
            auto saved = read_key(key_file);
            if ( ! saved) {
                co_return std::unexpected(saved.error());
            }
            key = std::move(*saved);
        }
        bool const generated = incoming && ! key;
        if (generated) {
            auto reply = co_await request(*made, "DEST GENERATE SIGNATURE_TYPE=7", "DEST REPLY");
            if ( ! reply) {
                co_return std::unexpected(reply.error());
            }
            // A DEST REPLY that succeeds carries no RESULT, or RESULT=OK.
            bool const refused = ! result_of(*reply).empty() && result_of(*reply) != "OK";
            auto priv = field(*reply, "PRIV");
            auto const pub = field(*reply, "PUB");
            wipe(*reply);
            if (refused || ! priv || ! pub) {
                if (priv) {
                    pseudo_random::wipe(*priv);
                }
                co_return std::unexpected(refused ? error::operation_failed : error::bad_stream);
            }
            auto const own = address_of(*priv, true);
            auto const announced = address_of(*pub, false);
            if ( ! own || ! announced || *own != *announced) {
                pseudo_random::wipe(*priv);
                co_return std::unexpected(error::bad_stream);
            }
            key = std::move(*priv);
        }
        auto const session_id = encode_base16(pseudo_random::generate<std::array<uint8_t, 16>>());
        auto status = co_await request(*made,
            "SESSION CREATE STYLE=STREAM ID=" + session_id + " DESTINATION=" + key.value_or("TRANSIENT") +
            " SIGNATURE_TYPE=7 i2cp.leaseSetEncType=4,0", "SESSION STATUS");
        auto const done = [&key](code failure) {
            if (key) {
                pseudo_random::wipe(*key);
            }
            return std::unexpected(failure);
        };
        if ( ! status) {
            co_return done(status.error());
        }
        if (auto const ok = require_ok(*status); ! ok) {
            wipe(*status);
            co_return done(ok.error());
        }
        if ( ! key) {
            auto transient = field(*status, "DESTINATION");
            if ( ! transient) {
                wipe(*status);
                co_return done(transient.error());
            }
            key = std::move(*transient);
        }
        wipe(*status);
        auto const own = address_of(*key, true);
        if ( ! own) {
            co_return done(own.error());
        }
        if (stopped) {
            co_return done(error::service_stopped);
        }
        // Only a destination the bridge took is kept.
        if (generated) {
            if (auto const kept = save_key(key_file, *key); ! kept) {
                co_return done(kept.error());
            }
        }
        pseudo_random::wipe(*key);
        control = made;
        id = session_id;
        published.store(boost::make_shared<authority>(*own));
        ring();
        spdlog::info("[sam] I2P address: {}", own->to_hostname());
        co_return std::expected<void, code>{};
    }

    ::asio::awaitable<void> run() {
        if (started) {
            co_return;
        }
        started = true;
        // A temporary key left by a process killed while saving one.
        std::error_code ignored;
        std::filesystem::remove(temporary_key_file(key_file), ignored);
        auto delay = std::chrono::seconds(1);
        while ( ! stopped) {
            auto const created = co_await with_deadline(create(), timeout);
            if (created && ! stopped) {
                delay = std::chrono::seconds(1);
                // SAM keeps the control socket idle while the session lasts:
                // its end, or anything it sends, ends the session.
                auto const session = control;
                if (session && session->pending.empty()) {
                    char byte{};
                    (void)co_await session->socket.async_read_some(::asio::buffer(&byte, 1),
                        ::asio::as_tuple(::asio::use_awaitable));
                }
            } else if ( ! created && ! stopped) {
                spdlog::debug("[sam] Session unavailable: {}", created.error().message());
            }
            disconnect();
            if (stopped) {
                break;
            }
            retry.expires_after(delay);
            auto const [ec] = co_await retry.async_wait(::asio::as_tuple(::asio::use_awaitable));
            if (ec) {
                break;
            }
            delay = std::min(delay * 2, std::chrono::seconds(60));
        }
        disconnect();
    }

    awaitable_expected<void> wait_ready() {
        auto const executor = co_await ::asio::this_coro::executor;
        while ( ! stopped && id.empty()) {
            // Taken before the wait: a change after this closes this one.
            auto const bell = changed;
            (void)co_await ::asio::experimental::make_select(::asio::experimental::receive(*bell))
                .async_wait(executor, {}, std::stop_token{}, ::asio::as_tuple(::asio::deferred));
        }
        if (stopped) {
            co_return std::unexpected(error::service_stopped);
        }
        co_return std::expected<void, code>{};
    }

    awaitable_expected<socket_type> open_stream(authority peer, std::string session_id) {
        auto const stream = exchange_socket();
        if (auto const connected = co_await connect_to(*stream, bridge); ! connected) {
            co_return std::unexpected(connected.error());
        }
        if (auto const greeted = co_await hello(*stream); ! greeted) {
            co_return std::unexpected(greeted.error());
        }
        auto const lookup = co_await request(*stream, "NAMING LOOKUP NAME=" + peer.to_hostname(), "NAMING REPLY");
        if ( ! lookup) {
            co_return std::unexpected(lookup.error());
        }
        if (auto const ok = require_ok(*lookup); ! ok) {
            co_return std::unexpected(ok.error());
        }
        auto const destination = field(*lookup, "VALUE");
        if ( ! destination) {
            co_return std::unexpected(destination.error());
        }
        // The name is the hash of its destination: a lookup that answers with
        // another one is refused before anything is sent to it.
        if (auto const named = address_of(*destination, false); ! named || *named != peer) {
            co_return std::unexpected(error::bad_stream);
        }
        auto const status = co_await request(*stream,
            "STREAM CONNECT ID=" + session_id + " DESTINATION=" + *destination + " SILENT=false", "STREAM STATUS");
        if ( ! status) {
            co_return std::unexpected(status.error());
        }
        if (auto const ok = require_ok(*status); ! ok) {
            if (result_of(*status) == "INVALID_ID") {
                session_gone(session_id);
            }
            co_return std::unexpected(ok.error());
        }
        co_return std::move(*stream);
    }

    awaitable_expected<socket_type> connect(authority peer, std::chrono::steady_clock::duration deadline) {
        if (stopped) {
            co_return std::unexpected(error::service_stopped);
        }
        if ( ! peer.is_i2p() || peer.port() != 0) {
            co_return std::unexpected(error::illegal_value);
        }
        if (id.empty()) {
            co_return std::unexpected(error::operation_failed);
        }
        auto const session_id = id;
        auto stream = co_await with_deadline(open_stream(peer, session_id), deadline);
        if ( ! stream) {
            co_return std::unexpected(stream.error());
        }
        // A stream opened under a session that has gone is gone with it.
        if (stopped || id != session_id) {
            co_return std::unexpected(error::operation_failed);
        }
        co_return std::move(*stream);
    }

    awaitable_expected<void> open_accept(socket_type& stream, std::string session_id) {
        if (auto const connected = co_await connect_to(stream, bridge); ! connected) {
            co_return std::unexpected(connected.error());
        }
        if (auto const greeted = co_await hello(stream); ! greeted) {
            co_return std::unexpected(greeted.error());
        }
        auto const status = co_await request(stream, "STREAM ACCEPT ID=" + session_id + " SILENT=false",
            "STREAM STATUS");
        if ( ! status) {
            co_return std::unexpected(status.error());
        }
        if (auto const ok = require_ok(*status); ! ok) {
            if (result_of(*status) == "INVALID_ID") {
                session_gone(session_id);
            }
            co_return std::unexpected(ok.error());
        }
        co_return std::expected<void, code>{};
    }

    awaitable_expected<sam_inbound> accept() {
        if (stopped) {
            co_return std::unexpected(error::service_stopped);
        }
        if ( ! incoming || id.empty()) {
            co_return std::unexpected(error::operation_failed);
        }
        auto const session_id = id;
        auto const stream = exchange_socket();
        if (auto const opened = co_await with_deadline(open_accept(*stream, session_id), timeout); ! opened) {
            co_return std::unexpected(opened.error());
        }
        // The caller arrives as its destination, a line on this stream. Its
        // first byte has no deadline: no caller for a while is no failure,
        // and only a stop or the end of the session ends that wait.
        char first{};
        auto const [ec, count] = co_await ::asio::async_read(*stream, ::asio::buffer(&first, 1),
            ::asio::as_tuple(::asio::use_awaitable));
        if (ec) {
            co_return std::unexpected(error::boost_to_error_code(ec));
        }
        if (first == '\n' || ! printable(std::string_view(&first, 1))) {
            co_return std::unexpected(error::bad_stream);
        }
        auto const line = co_await with_deadline(read_line(*stream, std::string(1, first)), timeout);
        if ( ! line) {
            co_return std::unexpected(line.error());
        }
        // The bridge reports a failure after the accept with a status line
        // in place of the destination.
        if (line->starts_with("STREAM STATUS")) {
            auto const status = parse_reply(*line, "STREAM STATUS");
            if (status && result_of(*status) == "INVALID_ID") {
                session_gone(session_id);
            }
            co_return std::unexpected(status ? error::operation_failed : error::bad_stream);
        }
        auto const peer = address_of(*line, false);
        if ( ! peer) {
            co_return std::unexpected(peer.error());
        }
        if (stopped || id != session_id) {
            co_return std::unexpected(error::operation_failed);
        }
        co_return sam_inbound{std::move(*stream), *peer};
    }
};

sam_session::sam_session(::asio::any_io_executor executor, ::asio::ip::tcp::endpoint bridge,
    kth::path private_key_file, bool accept_incoming, std::chrono::steady_clock::duration timeout)
    : state_(std::make_shared<state>(std::move(executor), std::move(bridge), std::move(private_key_file),
        accept_incoming, timeout))
{}

sam_session::~sam_session() {
    stop();
}

::asio::awaitable<void> sam_session::run() {
    auto const self = state_;
    co_await ::asio::co_spawn(self->strand, [self]() -> ::asio::awaitable<void> {
        co_await self->run();
    }, ::asio::use_awaitable);
}

void sam_session::stop() {
    auto const self = state_;
    ::asio::post(self->strand, [self] {
        self->stopped = true;
        self->disconnect();
        self->retry.cancel();
        self->ring();
    });
}

bool sam_session::ready() const {
    return state_->published.load() != nullptr;
}

std::optional<infrastructure::config::authority> sam_session::local_address() const {
    if (auto const address = state_->published.load()) {
        return *address;
    }
    return std::nullopt;
}

awaitable_expected<void> sam_session::wait_ready() {
    auto const self = state_;
    co_return co_await ::asio::co_spawn(self->strand, [self]() -> awaitable_expected<void> {
        co_return co_await self->wait_ready();
    }, ::asio::use_awaitable);
}

// co_spawn needs a result it can default-construct, and a socket is not one:
// the result crosses the strand inside an optional, which always holds it.
awaitable_expected<::asio::ip::tcp::socket> sam_session::connect(
    infrastructure::config::authority peer, std::chrono::steady_clock::duration deadline)
{
    auto const self = state_;
    auto result = co_await ::asio::co_spawn(self->strand,
        [self, peer, deadline]() -> ::asio::awaitable<std::optional<std::expected<socket_type, code>>> {
            co_return co_await self->connect(peer, deadline);
        }, ::asio::use_awaitable);
    if ( ! result) {
        co_return std::unexpected(error::operation_failed);
    }
    co_return std::move(*result);
}

awaitable_expected<sam_inbound> sam_session::accept() {
    auto const self = state_;
    auto result = co_await ::asio::co_spawn(self->strand,
        [self]() -> ::asio::awaitable<std::optional<std::expected<sam_inbound, code>>> {
            co_return co_await self->accept();
        }, ::asio::use_awaitable);
    if ( ! result) {
        co_return std::unexpected(error::operation_failed);
    }
    co_return std::move(*result);
}

} // namespace kth::network
