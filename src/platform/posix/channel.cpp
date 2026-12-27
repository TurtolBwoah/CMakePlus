#include <cmakeplus/platform/channel.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace cmakeplus::platform {

namespace {

std::unexpected<diag::Error> failed(std::string_view what) { return diag::fail("", std::format("{}: {}", what, std::strerror(errno))); }

void closeOnExec(int fd) { ::fcntl(fd, F_SETFD, FD_CLOEXEC); }

bool writeAll(int fd, const char* p, std::size_t n) {
    while (n > 0) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

bool readAll(int fd, char* p, std::size_t n) {
    while (n > 0) {
        const ssize_t r = ::read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

sockaddr_un addressOf(const std::string& path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
    return a;
}

// Writing to a side that is gone is an error of the write, not a signal.
void ignorePipeSignal() { ::signal(SIGPIPE, SIG_IGN); }

}  // namespace

diag::Result<Channel> Channel::spawn(const std::vector<std::string>& argv) {
    ignorePipeSignal();
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return failed("socketpair");
    closeOnExec(fds[0]);
    closeOnExec(fds[1]);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    // A group of its own: Ctrl+C reaches Ninja, and this ends with the channel.
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, args[0], &actions, &attr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    ::close(fds[1]);
    if (rc != 0) {
        ::close(fds[0]);
        errno = rc;
        return failed("cannot start " + argv.front());
    }
    return Channel(fds[0], fds[0], pid);
}

diag::Result<Channel> Channel::stdio() {
    ignorePipeSignal();
    const int in = ::dup(0), out = ::dup(1);
    if (in < 0 || out < 0) return failed("dup");
    closeOnExec(in);
    closeOnExec(out);
    // Children must not read from it either.
    const int null = ::open("/dev/null", O_RDONLY);
    if (null < 0 || ::dup2(null, 0) < 0 || ::dup2(2, 1) < 0) return failed("dup2");
    ::close(null);
    return Channel(in, out, -1);
}

std::optional<Channel> Channel::connect(const std::string& address) {
    ignorePipeSignal();
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return std::nullopt;
    closeOnExec(fd);
    const sockaddr_un a = addressOf(address);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
        ::close(fd);
        return std::nullopt;
    }
    return Channel(fd, fd, -1);
}

Channel::~Channel() {
    if (in_ >= 0) ::close(in_);
    if (out_ >= 0 && out_ != in_) ::close(out_);
    if (child_ > 0) {
        int status = 0;
        // It sees the end of its input. One that hangs all the same is ended.
        for (int i = 0; i < 100; ++i) {
            if (::waitpid(child_, &status, WNOHANG) != 0) return;
            ::usleep(10'000);
        }
        ::kill(child_, SIGTERM);
        ::waitpid(child_, &status, 0);
    }
}

bool Channel::send(std::string_view message) {
    const std::uint64_t n = message.size();
    char head[8];
    std::memcpy(head, &n, 8);  // little-endian hosts only, as Ninja's own files
    return writeAll(out_, head, 8) && writeAll(out_, message.data(), message.size());
}

bool Channel::sendRaw(std::string_view bytes) { return writeAll(out_, bytes.data(), bytes.size()); }

std::optional<std::string> Channel::receive() {
    char head[8];
    std::uint64_t n = 0;
    if (!readAll(in_, head, 8)) return std::nullopt;
    std::memcpy(&n, head, 8);
    if (n > (std::uint64_t{1} << 32)) return std::nullopt;  // not ours: a login script that prints
    std::string s;
    // Grown as it arrives, not to what the other side promises.
    while (s.size() < n) {
        const std::size_t at = s.size(), part = static_cast<std::size_t>(std::min<std::uint64_t>(n - at, 1 << 24));
        s.resize(at + part);
        if (!readAll(in_, s.data() + at, part)) return std::nullopt;
    }
    return s;
}

void Channel::shutdown() noexcept {
    ::shutdown(in_, SHUT_RDWR);
}

diag::Result<LocalServer> LocalServer::open() {
    std::error_code ec;
    std::string dir = toUtf8(std::filesystem::temp_directory_path(ec)) + "/cmakeplus-XXXXXX";
    // Short: a socket's address has room for about 100 characters.
    if (ec || dir.size() > 80) dir = "/tmp/cmakeplus-XXXXXX";
    if (!::mkdtemp(dir.data())) return failed("mkdtemp");  // only this user can enter it
    const std::string path = dir + "/s";
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    const sockaddr_un a = addressOf(path);
    if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 256) != 0) {
        auto e = failed("cannot listen on " + path);
        if (fd >= 0) ::close(fd);
        std::filesystem::remove_all(dir, ec);
        return e;
    }
    int wake[2];
    if (::pipe(wake) != 0) {
        auto e = failed("pipe");
        ::close(fd);
        std::filesystem::remove_all(dir, ec);
        return e;
    }
    for (const int f : {fd, wake[0], wake[1]}) closeOnExec(f);
    ::fcntl(fd, F_SETFL, O_NONBLOCK);  // one that gave up between poll and accept
    return LocalServer(fd, wake[0], wake[1], path);
}

std::optional<Channel> LocalServer::accept() {
    while (true) {
        // Not shutdown() to end it: on macOS that does not wake accept().
        pollfd ready[2] = {{fd_, POLLIN, 0}, {wake_, POLLIN, 0}};
        if (::poll(ready, 2, -1) < 0 && errno != EINTR) return std::nullopt;
        if (ready[1].revents) return std::nullopt;
        const int fd = ::accept(fd_, nullptr, nullptr);
        if (fd >= 0) {
            closeOnExec(fd);
            ::fcntl(fd, F_SETFL, 0);  // macOS hands O_NONBLOCK on
            return Channel(fd, fd, -1);
        }
        if (errno != EINTR && errno != ECONNABORTED && errno != EAGAIN) return std::nullopt;
    }
}

void LocalServer::stop() noexcept { (void)writeAll(waker_, "", 1); }

LocalServer::~LocalServer() {
    if (fd_ < 0) return;
    for (const int f : {fd_, wake_, waker_}) ::close(f);
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(address_).parent_path(), ec);
}

}  // namespace cmakeplus::platform
