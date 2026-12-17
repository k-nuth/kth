// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_DETAIL_NOISE_FILE_HPP
#define KTH_NODE_DETAIL_NOISE_FILE_HPP

#include <kth/node/sv2/feature.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#if ! defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <kth/infrastructure/hash_define.hpp>
#include <kth/infrastructure/utility/data.hpp>
#include <kth/infrastructure/utility/pseudo_random.hpp>
#include <kth/node/detail/scope_action.hpp>

// The key and certificate files of the Noise transport. Every system call goes
// through an Operations object that belongs to the call, so a test can make
// one fail at any step without replacing a process-wide function while other
// tests run.

namespace kth::node::detail {

struct noise_file_status {
    bool regular = false;
    bool owned = false;
    bool private_file = false;
    uint64_t size = 0;
};

inline std::string noise_file_error(std::string const& what, std::filesystem::path const& path,
    int code) {
    return what + " " + path.string() + ": " + std::strerror(code);
}

inline std::string noise_file_unflushed(std::filesystem::path const& path, int code) {
    return path.string() + " is in place, but its directory cannot be flushed, so it may not "
        "survive a crash: " + std::strerror(code);
}

// Why create_noise_file did not write its file. With `in_place`, the file was
// linked at its path and only its directory could not be flushed: it is
// there, whole, and may not survive a crash. Otherwise nothing is at the path.
struct noise_file_failure {
    std::string message;
    bool in_place = false;
};

// The `Size` bytes of an open file, which must be a regular file of exactly
// that size and, when `owner_only`, belong to this user with no access for
// group or others. Takes the descriptor and closes it.
template <size_t Size, typename Operations>
[[nodiscard]]
std::expected<byte_array<Size>, std::string> read_noise_file(Operations& operations,
    int fd, std::filesystem::path const& path, bool owner_only) {
    scope_action close([&] { operations.close(fd); }, true);
    auto const status = operations.inspect(fd);
    if ( ! status) return std::unexpected(noise_file_error("cannot inspect", path, status.error()));
    if ( ! status->regular) return std::unexpected(path.string() + " is not a regular file");
    if (owner_only && ! status->owned) {
        return std::unexpected(path.string() + " belongs to another user");
    }
    if (owner_only && ! status->private_file) {
        return std::unexpected(path.string() + " can be read by group or others; it must be 0600");
    }
    if (status->size != Size) {
        return std::unexpected(path.string() + " holds " + std::to_string(status->size)
            + " bytes, not " + std::to_string(Size));
    }
    byte_array<Size> bytes{};
    scope_action erase([&] { pseudo_random::wipe(bytes); }, true);
    size_t received = 0;
    while (received < bytes.size()) {
        auto const count = operations.read(fd, byte_span_mut{bytes}.subspan(received));
        if (count == -1 && operations.error() == EINTR) continue;
        if (count == -1) return std::unexpected(noise_file_error("cannot read", path, operations.error()));
        if (count == 0) return std::unexpected(path.string() + " ended early");
        received += size_t(count);
    }
    return bytes;
}

// Writes `bytes` to a new file at `path` only while no file is there: a
// secret key, or a certificate signed offline. The bytes go to a temporary
// file beside it, created owner-only and locked, written in full and flushed
// to disk; then the temporary file is linked to `path`, which fails if a file
// appeared there meanwhile, and the directory is flushed. A rename would
// replace such a file. The temporary name is removed on every path, and only
// then is it closed, which releases its lock: until then another start
// sharing the directory leaves it alone. A failed write leaves nothing at
// `path`, so the next start creates the key again instead of refusing a short
// file. False when a file was already at `path`, which is then left as it is.
// Once linked, the file is in place whatever follows: a directory that cannot
// be flushed is a failure `in_place`, which keep_noise_file takes up.
template <typename Operations>
[[nodiscard]]
std::expected<bool, noise_file_failure> create_noise_file(Operations& operations,
    std::filesystem::path const& path, byte_span bytes) {
    auto const failed = [](std::string message) {
        return std::unexpected(noise_file_failure{std::move(message)});
    };
    auto const temporary = operations.create_temporary(path);
    if ( ! temporary) return failed(noise_file_error("cannot create a temporary file beside",
        path, temporary.error()));
    int const fd = temporary->first;
    std::filesystem::path const name = temporary->second;
    // Its bytes are flushed before it is linked: closing it reports nothing
    // that a failed flush would not have.
    scope_action remove([&] {
        operations.unlink(name);
        operations.close(fd);
    }, true);
    // Locked before a byte is written: another start sharing the directory
    // removes a temporary that holds bytes and that it can lock, as one a
    // killed start left (stale_temporaries). One that cannot be locked is
    // not written, since such a start could take its lock while it is.
    if (operations.lock(fd) != 0) {
        return failed(noise_file_error("cannot lock", name, operations.error()));
    }
    if (operations.secure(fd) != 0) {
        return failed(noise_file_error("cannot make owner-only", name, operations.error()));
    }
    size_t written = 0;
    while (written < bytes.size()) {
        auto const count = operations.write(fd, bytes.subspan(written));
        if (count == -1 && operations.error() == EINTR) continue;
        if (count <= 0) {
            return failed(noise_file_error("cannot write", name,
                count == 0 ? EIO : operations.error()));
        }
        written += size_t(count);
    }
    if (operations.sync(fd) != 0) {
        return failed(noise_file_error("cannot flush", name, operations.error()));
    }
    if (operations.link(name, path) != 0) {
        auto const code = operations.error();
        if (code == EEXIST) return false;
        return failed(noise_file_error("cannot create", path, code));
    }
    if (operations.sync_directory(path) != 0) {
        return std::unexpected(noise_file_failure{noise_file_unflushed(path, operations.error()), true});
    }
    return true;
}

// The file at `path`, which create_noise_file did not write: it found one
// there, or linked one and could not flush its directory, as an earlier run
// may have too. It is never replaced. `check` takes its bytes and returns
// what they hold when they are what the caller would have written, or why
// not; when they are, the directory is flushed, so that the file survives a
// crash from then on.
template <size_t Size, typename Operations, typename Check>
[[nodiscard]]
std::invoke_result_t<Check&, byte_array<Size> const&> keep_noise_file(Operations& operations,
    std::filesystem::path const& path, bool owner_only, Check check) {
    auto const refused = [&](std::string const& why) {
        return std::unexpected(path.string() + " already exists, and is not replaced: " + why);
    };
    auto const fd = operations.open_read(path);
    if (fd == -1) return refused(noise_file_error("cannot open", path, operations.error()));
    auto bytes = read_noise_file<Size>(operations, fd, path, owner_only);
    if ( ! bytes) return refused(bytes.error());
    scope_action erase([&] { pseudo_random::wipe(*bytes); }, true);
    auto kept = check(std::as_const(*bytes));
    if ( ! kept) return refused(kept.error());
    if (operations.sync_directory(path) != 0) {
        return std::unexpected(noise_file_unflushed(path, operations.error()));
    }
    return kept;
}

// The 32-byte secret at `path`, created from `generate()` when no file is
// there. An existing file that cannot be used is refused and never replaced.
template <typename Operations, typename Generate>
[[nodiscard]]
std::expected<hash_digest, std::string> load_noise_secret(Operations& operations,
    std::filesystem::path const& path, Generate generate) {
    auto fd = operations.open_read(path);
    if (fd == -1 && operations.error() == ENOENT) {
        auto secret = generate();
        scope_action erase([&] { pseudo_random::wipe(secret); }, true);
        auto const created = create_noise_file(operations, path, secret);
        if ( ! created) return std::unexpected(created.error().message);
        if (*created) return secret;
        // Another process created it first; that one is the key.
        fd = operations.open_read(path);
    }
    if (fd == -1) return std::unexpected(noise_file_error("cannot open", path, operations.error()));
    return read_noise_file<32>(operations, fd, path, true);
}

#if ! defined(_WIN32)

// The node's own file operations, on POSIX systems.
struct posix_noise_file_operations {
    // O_NOFOLLOW refuses a symbolic link as the file itself; the directories
    // on its path may be links.
    int open_read(std::filesystem::path const& path) const {
        return ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    }
    // A fresh name beside the key, so that linking it is atomic. O_EXCL and
    // mode 0600 protect the secret from its first byte, without changing the
    // umask while other node tasks create files. The name is
    // `<key>.tmp.<process id>.<random>`, so a later start can tell what it
    // is.
    std::expected<std::pair<int, std::filesystem::path>, int> create_temporary(
        std::filesystem::path const& path) const {
        std::random_device random;
        auto const prefix = path.string() + ".tmp." + std::to_string(::getpid()) + ".";
        for (int attempt = 0; attempt < 16; ++attempt) {
            std::filesystem::path const temporary(prefix + std::to_string(random()));
            auto const fd = ::open(temporary.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd != -1) return std::pair{fd, temporary};
            if (errno != EEXIST) return std::unexpected(errno);
        }
        return std::unexpected(EEXIST);
    }
    // The temporary's lock, taken before a byte is written and held until
    // the writer has removed its name and closed it: see stale_temporaries.
    // Any failure but an interruption is returned, as on a file system
    // without locks, and the temporary is then not written.
    int lock(int fd) const {
        while (::flock(fd, LOCK_EX) != 0) {
            if (errno != EINTR) return -1;
        }
        return 0;
    }
    // The temporaries of `path` that a start killed before it removed them
    // left behind, each holding a whole key. Only regular files of this user,
    // never links, named `<key>.tmp.<process id>.<random>`, that hold bytes
    // and that no one holds locked: a start writing one holds its lock until
    // it has removed the name. The process id does not decide: containers
    // that share a directory each have their own process ids, and often run
    // the node as process 1. An empty temporary is one created and not locked
    // yet, with no key in it, and one whose lock cannot be taken, as on a
    // file system without locks, is left too. A directory that cannot be read
    // lists nothing.
    std::vector<std::filesystem::path> stale_temporaries(std::filesystem::path const& path) const {
        std::vector<std::filesystem::path> stale;
        auto directory = path.parent_path();
        if (directory.empty()) directory = ".";
        auto const prefix = path.filename().string() + ".tmp.";
        // A whole decimal number, or why the text is not one.
        auto const number = [](std::string_view text) -> std::expected<long long, std::errc> {
            if (text.empty() || ! std::all_of(text.begin(), text.end(),
                    [](char c) { return c >= '0' && c <= '9'; })) {
                return std::unexpected(std::errc::invalid_argument);
            }
            long long value = 0;
            auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc{}) return std::unexpected(error);
            if (end != text.data() + text.size()) return std::unexpected(std::errc::invalid_argument);
            return value;
        };
        std::error_code ec;
        for (std::filesystem::directory_iterator entry(directory, ec), last;
                ! ec && entry != last; entry.increment(ec)) {
            auto const name = entry->path().filename().string();
            if ( ! name.starts_with(prefix)) continue;
            auto const rest = std::string_view(name).substr(prefix.size());
            auto const dot = rest.find('.');
            if (dot == std::string_view::npos) continue;
            auto const owner = number(rest.substr(0, dot));
            if ( ! owner || ! number(rest.substr(dot + 1)) || *owner <= 0
                || *owner != ::pid_t(*owner)) {
                continue;
            }
            struct stat status{};
            if (::lstat(entry->path().c_str(), &status) != 0) continue;
            if ( ! S_ISREG(status.st_mode) || status.st_uid != ::geteuid()) continue;
            if ( ! abandoned(entry->path())) continue;
            stale.push_back(entry->path());
        }
        return stale;
    }
    // Whether the file at `path`, a regular file of this user, holds bytes
    // and no one holds its lock. The lock taken to see is released at once.
    static bool abandoned(std::filesystem::path const& path) {
        auto const fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd == -1) return false;
        scope_action release([fd] { ::close(fd); }, true);
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) return false;
        struct stat status{};
        if (::fstat(fd, &status) != 0) return false;
        return S_ISREG(status.st_mode) && status.st_uid == ::geteuid() && status.st_size > 0;
    }
    int secure(int fd) const { return ::fchmod(fd, 0600); }
    std::expected<noise_file_status, int> inspect(int fd) const {
        struct stat status{};
        if (::fstat(fd, &status) != 0) return std::unexpected(errno);
        return noise_file_status{bool(S_ISREG(status.st_mode)), status.st_uid == ::geteuid(),
            (status.st_mode & 0077) == 0, uint64_t(status.st_size)};
    }
    std::ptrdiff_t read(int fd, byte_span_mut bytes) const {
        return ::read(fd, bytes.data(), bytes.size());
    }
    std::ptrdiff_t write(int fd, byte_span bytes) const {
        return ::write(fd, bytes.data(), bytes.size());
    }
    int sync(int fd) const { return ::fsync(fd); }
    int close(int fd) const { return ::close(fd); }
    int link(std::filesystem::path const& from, std::filesystem::path const& to) const {
        return ::link(from.c_str(), to.c_str());
    }
    int unlink(std::filesystem::path const& path) const { return ::unlink(path.c_str()); }
    // The new name is durable only once its directory is flushed too.
    int sync_directory(std::filesystem::path const& path) const {
        auto directory = path.parent_path();
        if (directory.empty()) directory = ".";
        auto const fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd == -1) return -1;
        auto const result = ::fsync(fd);
        auto const code = errno;
        ::close(fd);
        errno = code;
        return result;
    }
    int error() const { return errno; }
};

#endif

} // namespace kth::node::detail

#endif // KTH_NODE_DETAIL_NOISE_FILE_HPP
