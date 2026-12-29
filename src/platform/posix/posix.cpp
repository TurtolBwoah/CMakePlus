// POSIX implementation of the platform layer (Linux, macOS, the BSDs).
#include <windhover/diag/log.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include "../detail/sys.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <format>
#include <fstream>
#include <limits>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <poll.h>
#include <sched.h>
#include <spawn.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/personality.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/sysctl.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace windhover::platform {

namespace detail {

unsigned long currentProcessId() noexcept { return static_cast<unsigned long>(::getpid()); }

diag::Result<void> replaceFile(const std::filesystem::path& from, const std::filesystem::path& to) {
    // fsync the data before the rename so a crash never exposes an empty file.
    int fd = ::open(from.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
    if (::rename(from.c_str(), to.c_str()) != 0)
        return diag::fail("", std::format("cannot rename '{}' to '{}': {}", toUtf8(from), toUtf8(to),
                                          std::strerror(errno)));
    const auto dir = to.parent_path().empty() ? std::filesystem::path(".") : to.parent_path();
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
    return {};
}

diag::Result<void> writeAndRename(const std::filesystem::path& tmp, const std::filesystem::path& to,
                                  const NextBytes& next, bool executable) {
    auto failed = [&](std::string_view what, int err) {
        ::unlink(tmp.c_str());
        return diag::fail("", std::format("cannot {} '{}': {}", what, toUtf8(to), std::strerror(err)));
    };
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, executable ? 0777 : 0666);
    if (fd < 0) return failed("write", errno);
    while (true) {
        auto bytes = next();
        if (!bytes) {
            ::close(fd);
            return failed("write", ECANCELED);
        }
        if (bytes->empty()) break;
        while (!bytes->empty()) {
            const ssize_t n = ::write(fd, bytes->data(), bytes->size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                const int err = n < 0 ? errno : ENOSPC;
                ::close(fd);
                return failed("write", err);
            }
            bytes->remove_prefix(static_cast<std::size_t>(n));
        }
    }
    if (::close(fd) != 0) return failed("write", errno);
    if (::rename(tmp.c_str(), to.c_str()) != 0) return failed("replace", errno);
    return {};
}

bool cloneAndRename(const std::filesystem::path& from, const std::filesystem::path& tmp, const std::filesystem::path& to,
                    [[maybe_unused]] bool executable) {
#ifdef FICLONE
    const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, executable ? 0777 : 0666);
    bool ok = out >= 0 && ::ioctl(out, FICLONE, in) == 0;
    ::close(in);
    if (out < 0) return false;
    ok = ::close(out) == 0 && ok && ::rename(tmp.c_str(), to.c_str()) == 0;
    if (!ok) ::unlink(tmp.c_str());
    return ok;
#else
    (void)from, (void)tmp, (void)to;
    return false;
#endif
}

}  // namespace detail

Result<std::string> readFile(const fs::path& p) {
    std::ifstream in(longPathSafe(p), std::ios::binary);
    if (!in) return diag::fail("", std::format("cannot open '{}' for reading", toUtf8(p)));
    std::string data;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size > 0) {
        data.resize(static_cast<std::size_t>(size));
        in.seekg(0, std::ios::beg);
        in.read(data.data(), static_cast<std::streamsize>(data.size()));
    }
    if (in.bad()) return diag::fail("", std::format("error while reading '{}'", toUtf8(p)));
    return data;
}

fs::path longPathSafe(const fs::path& p) { return p; }

namespace {
std::int64_t ns(const struct timespec& t) { return static_cast<std::int64_t>(t.tv_sec) * 1000000000 + t.tv_nsec; }
#if defined(__APPLE__)
std::int64_t mtimeNs(const struct stat& st) { return ns(st.st_mtimespec); }
std::int64_t ctimeNs(const struct stat& st) { return ns(st.st_ctimespec); }
#else
std::int64_t mtimeNs(const struct stat& st) { return ns(st.st_mtim); }
std::int64_t ctimeNs(const struct stat& st) { return ns(st.st_ctim); }
#endif
}  // namespace

FileSig fileSignature(const fs::path& p) noexcept {
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return {};
    return {true, static_cast<std::uint64_t>(st.st_size), mtimeNs(st), ctimeNs(st),
            static_cast<std::uint64_t>(st.st_ino) ^ (static_cast<std::uint64_t>(st.st_dev) << 48)};
}

FileStat statFile(const fs::path& p) noexcept {
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return {};
    return {true, S_ISDIR(st.st_mode), S_ISREG(st.st_mode) ? static_cast<std::uint64_t>(st.st_size) : 0, mtimeNs(st)};
}

Result<fs::path> executablePath() {
    std::error_code ec;
#if defined(__APPLE__)
    std::uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (::_NSGetExecutablePath(buf.data(), &size) == 0)
        if (auto p = fs::canonical(buf.c_str(), ec); !ec) return p;
    return diag::fail("", "cannot determine the executable path");
#elif defined(__FreeBSD__) || defined(__DragonFly__)
    const int query[] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    char buf[PATH_MAX];
    std::size_t size = sizeof buf;
    if (::sysctl(query, 4, buf, &size, nullptr, 0) == 0) return fs::path(buf);
    return diag::fail("", "cannot determine the executable path");
#else
    auto p = fs::read_symlink("/proc/self/exe", ec);
    if (ec) return diag::fail("", "cannot determine the executable path");
    return p;
#endif
}

Result<fs::path> executableDir() {
    auto p = executablePath();
    if (!p) return p;
    return p->parent_path();
}

std::optional<fs::path> userCacheDir() {
    if (auto x = getEnv("XDG_CACHE_HOME"); x && !x->empty()) return fromUtf8(*x) / "windhover";
    if (auto h = getEnv("HOME"); h && !h->empty()) return fromUtf8(*h) / ".cache" / "windhover";
    return std::nullopt;
}

std::optional<std::string> getEnv(std::string_view name) {
    const char* v = std::getenv(std::string(name).c_str());
    // Settings from its former names still count: KESTREL_X where WINDHOVER_X is not set, then CMAKEPLUS_X.
    if (!v && name.starts_with("WINDHOVER_")) return getEnv("KESTREL_" + std::string(name.substr(10)));
    if (!v && name.starts_with("KESTREL_")) return getEnv("CMAKEPLUS_" + std::string(name.substr(8)));
    if (!v) return std::nullopt;
    return std::string(v);
}

Environment currentEnvironment() {
    Environment env;
    for (char** e = environ; e && *e; ++e) {
        std::string_view kv(*e);
        auto eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        env.emplace_back(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1)));
    }
    std::ranges::sort(env);
    return env;
}

std::optional<fs::path> findOnPath(std::string_view name) {
    if (name.find('/') != std::string_view::npos) {
        fs::path p(name);
        if (::access(p.c_str(), X_OK) == 0) return p;
        return std::nullopt;
    }
    auto path = getEnv("PATH");
    if (!path) return std::nullopt;
    std::string_view rest = *path;
    while (true) {
        auto colon = rest.find(':');
        std::string_view dir = rest.substr(0, colon);
        if (!dir.empty()) {
            fs::path cand = fs::path(dir) / name;
            std::error_code ec;
            if (::access(cand.c_str(), X_OK) == 0 && !fs::is_directory(cand, ec)) return cand;
        }
        if (colon == std::string_view::npos) break;
        rest.remove_prefix(colon + 1);
    }
    return std::nullopt;
}

namespace {

// Both ends close-on-exec, atomically where possible: a write end leaked
// into a child spawned concurrently by another thread would hold the
// pipe open and delay EOF until that child exits.
bool closeOnExecPipe(int (&fds)[2]) {
#if defined(__linux__)
    return ::pipe2(fds, O_CLOEXEC) == 0;
#else
    if (::pipe(fds) != 0) return false;
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
}

struct Spawned {
    pid_t pid = -1;
    int outFd = -1;
};

// `keepFd`: a close-on-exec descriptor that this child inherits anyway.
Result<Spawned> spawnChild(const ProcessSpec& spec, bool capture, bool ownGroup, int keepFd = -1) {
    std::string exe = spec.exe.string();
    if (spec.exe.is_relative() && !spec.exe.has_parent_path()) {
        auto found = findOnPath(exe);
        if (!found) return diag::fail("", std::format("program '{}' not found on PATH", exe));
        exe = found->string();
    }
    std::vector<std::string> argvStore;
    argvStore.push_back(exe);
    argvStore.insert(argvStore.end(), spec.args.begin(), spec.args.end());
    std::vector<char*> argv;
    for (auto& a : argvStore) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::vector<std::string> envStore;
    std::vector<char*> envp;
    if (spec.env) {
        for (const auto& [k, v] : *spec.env) envStore.push_back(k + "=" + v);
        for (auto& e : envStore) envp.push_back(e.data());
        envp.push_back(nullptr);
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETSIGDEF;
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    if (ownGroup) {
        flags |= POSIX_SPAWN_SETPGROUP;
        posix_spawnattr_setpgroup(&attr, 0);
    }
    posix_spawnattr_setflags(&attr, flags);

    int pipeFds[2] = {-1, -1};
    if (capture) {
        // dup2 clears close-on-exec on the child's stdout/stderr.
        if (!closeOnExecPipe(pipeFds)) return diag::fail("", "pipe() failed");
        posix_spawn_file_actions_adddup2(&actions, pipeFds[1], 1);
        posix_spawn_file_actions_adddup2(&actions, pipeFds[1], 2);
        posix_spawn_file_actions_addclose(&actions, pipeFds[1]);
    }
#if defined(__APPLE__)
    if (keepFd >= 0) posix_spawn_file_actions_addinherit_np(&actions, keepFd);
#else
    // On the same number dup2 only clears close-on-exec, in the child alone.
    if (keepFd >= 0) posix_spawn_file_actions_adddup2(&actions, keepFd, keepFd);
#endif
    if (!spec.cwd.empty()) {
#if defined(__APPLE__) || defined(__FreeBSD__) || (defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29)))
        posix_spawn_file_actions_addchdir_np(&actions, spec.cwd.c_str());
#else
        return diag::fail("", "changing the working directory of a child is not supported here");
#endif
    }

    pid_t pid = -1;
#if defined(__linux__)
    // The persona is inherited at exec; set it around the spawn only.
    int oldPersona = -1;
    if (spec.stableAddresses) {
        oldPersona = ::personality(0xffffffff);
        if (oldPersona != -1 && ::personality(static_cast<unsigned long>(oldPersona) | ADDR_NO_RANDOMIZE) == -1)
            oldPersona = -1;
    }
#endif
    const int rc = ::posix_spawn(&pid, exe.c_str(), &actions, &attr, argv.data(),
                                 spec.env ? envp.data() : environ);
#if defined(__linux__)
    if (oldPersona != -1) (void)::personality(static_cast<unsigned long>(oldPersona));
#endif
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (capture) ::close(pipeFds[1]);
    if (rc != 0) {
        if (capture) ::close(pipeFds[0]);
        return diag::fail("", std::format("cannot start '{}': {}", exe, std::strerror(rc)));
    }
    return Spawned{pid, capture ? pipeFds[0] : -1};
}

int decodeStatus(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

bool g_background = false;  // see startBackground

std::atomic<int> g_interrupts{0};
void onSigint(int) { g_interrupts.fetch_add(1); }

std::atomic<pid_t> g_stopsWithUs{0};
void onSigterm(int sig) {
    if (const pid_t group = g_stopsWithUs.load(); group > 0) ::kill(-group, SIGKILL);
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

}  // namespace

Result<ProcessResult> runProcess(const ProcessSpec& spec) {
    using Clock = std::chrono::steady_clock;
    auto sp = spawnChild(spec, spec.captureOutput, /*ownGroup=*/!g_background);
    if (!sp) return std::unexpected(sp.error());
    if (spec.stopsWithUs) {
        g_stopsWithUs = sp->pid;
        ::signal(SIGTERM, onSigterm);
    }
    ProcessResult result;
    const auto deadline = spec.timeout ? std::optional(Clock::now() + *spec.timeout) : std::nullopt;
    auto expired = [&] { return (deadline && Clock::now() >= *deadline) || (spec.cancel && *spec.cancel); };

    // Wait for the child to exit (or the deadline) while draining its output.
    // A grandchild that inherited the pipe must not keep us waiting after the
    // child itself has exited, so exit is checked independently of EOF: with a
    // descriptor of the process where the kernel has them, else by polling.
    int status = 0;
    bool exited = false;
    int fd = sp->outFd;
    int pidFd = -1;
#if defined(SYS_pidfd_open)
    pidFd = static_cast<int>(::syscall(SYS_pidfd_open, sp->pid, 0));
#endif
    char buf[65536];
    while (!exited) {
        if (fd < 0 && !deadline && !spec.cancel) {
            while (::waitpid(sp->pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        int waitMs = pidFd >= 0 ? -1 : fd >= 0 ? 20 : 2;
        if (pidFd >= 0 && deadline) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now()).count();
            waitMs = static_cast<int>(std::clamp<std::int64_t>(left, 0, std::numeric_limits<int>::max()));
        }
        if (spec.cancel && (waitMs < 0 || waitMs > 100)) waitMs = 100;
        pollfd pfds[2] = {{fd, POLLIN, 0}, {pidFd, POLLIN, 0}};  // poll() skips negative descriptors
        if (::poll(pfds, 2, waitMs) > 0 && pfds[0].revents) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n > 0) {
                result.output.append(buf, static_cast<std::size_t>(n));
            } else if (n == 0 || errno != EINTR) {
                ::close(fd);
                fd = -1;
            }
        }
        const pid_t r = ::waitpid(sp->pid, &status, WNOHANG);
        if (r == sp->pid || (r < 0 && errno != EINTR)) exited = true;
        else if (expired()) {
            result.timedOut = true;
            ::kill(-sp->pid, SIGKILL);
            while (::waitpid(sp->pid, &status, 0) < 0 && errno == EINTR) {
            }
            exited = true;
        }
    }
    if (pidFd >= 0) ::close(pidFd);
    // Kill anything the child left behind in its process group, then collect
    // the output that is still buffered in the pipe.
    ::kill(-sp->pid, SIGKILL);
    if (spec.stopsWithUs) g_stopsWithUs = 0;
    if (fd >= 0) {
        const auto drainUntil = Clock::now() + std::chrono::milliseconds(200);
        while (Clock::now() < drainUntil) {
            pollfd pfd{fd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n > 0) result.output.append(buf, static_cast<std::size_t>(n));
            else if (n == 0 || errno != EINTR) break;
        }
        ::close(fd);
    }
    result.exitCode = result.timedOut ? -1 : decodeStatus(status);
    return result;
}

namespace {

// Runs `start` (which returns the child's pid, or an error) and waits for it.
template <class Start>
Result<int> waitInteractive(Start&& start) {
    // The child stays in our process group so the terminal delivers Ctrl+C to it
    // directly (graceful shutdown). We count presses; on the second one we kill it.
    struct sigaction sa{}, old{};
    sa.sa_handler = onSigint;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, &old);
    g_interrupts = 0;

    const Result<pid_t> pid = start();
    if (!pid) {
        ::sigaction(SIGINT, &old, nullptr);
        return std::unexpected(pid.error());
    }
    int status = 0;
    bool killed = false;
    while (true) {
        const pid_t r = ::waitpid(*pid, &status, 0);
        if (r == *pid) break;
        if (r < 0 && errno == EINTR) {
            if (g_interrupts.load() >= 2 && !killed) {
                ::kill(*pid, SIGKILL);
                killed = true;
            }
            continue;
        }
        break;
    }
    ::sigaction(SIGINT, &old, nullptr);
    return decodeStatus(status);
}

}  // namespace

Result<int> runInteractive(const ProcessSpec& spec) {
    return waitInteractive([&] {
        return spawnChild(spec, false, /*ownGroup=*/false).transform([](const Spawned& s) { return s.pid; });
    });
}

Result<GatedChild> GatedChild::start(ProcessSpec spec, const std::string& gateVar) {
    int fds[2];
    if (!closeOnExecPipe(fds)) return diag::fail("", "pipe() failed");
    if (!spec.env) spec.env = currentEnvironment();
    spec.env->emplace_back(gateVar, std::to_string(fds[0]));
    const auto child = spawnChild(spec, false, /*ownGroup=*/false, fds[0]);
    ::close(fds[0]);
    if (!child) {
        ::close(fds[1]);
        return std::unexpected(child.error());
    }
    return GatedChild(child->pid, fds[1]);
}

GatedChild::~GatedChild() {
    if (child_ < 0) return;
    ::kill(static_cast<pid_t>(child_), SIGKILL);  // it only reads until the gate opens
    ::close(static_cast<int>(gate_));
    while (::waitpid(static_cast<pid_t>(child_), nullptr, 0) < 0 && errno == EINTR) {
    }
}

int GatedChild::finish() {
    return *waitInteractive([&]() -> Result<pid_t> {
        // A child that already gave up reports why through its exit code.
        const auto old = ::signal(SIGPIPE, SIG_IGN);
        while (::write(static_cast<int>(gate_), "1", 1) < 0 && errno == EINTR) {
        }
        ::signal(SIGPIPE, old);
        ::close(static_cast<int>(gate_));
        return static_cast<pid_t>(std::exchange(child_, -1));
    });
}

void binaryStdin() noexcept {}

bool stdinIsTerminal() noexcept {
    return ::isatty(0) != 0;
}

bool installConsoleSink() {
    // stdio is already UTF-8 on POSIX terminals; keep the default sink.
    const char* term = std::getenv("TERM");
    return ::isatty(2) && term && std::string_view(term) != "dumb" && !std::getenv("NO_COLOR");
}

unsigned hardwareConcurrency() noexcept {
#ifdef __linux__
    // Those this process may run on, as Ninja counts them.
    cpu_set_t set;
    if (::sched_getaffinity(0, sizeof set, &set) == 0 && CPU_COUNT(&set) > 0) return static_cast<unsigned>(CPU_COUNT(&set));
#endif
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : n;
}

std::uint64_t memoryMiB() noexcept {
    const long pages = ::sysconf(_SC_PHYS_PAGES), pageSize = ::sysconf(_SC_PAGESIZE);
    if (pages <= 0 || pageSize <= 0) return 0;
    std::uint64_t bytes = static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(pageSize);
    if (std::FILE* f = std::fopen("/sys/fs/cgroup/memory.max", "r")) {
        unsigned long long limit = 0;
        if (std::fscanf(f, "%llu", &limit) == 1 && limit > 0) bytes = std::min<std::uint64_t>(bytes, limit);  // else "max"
        std::fclose(f);
    }
    return bytes >> 20;
}

bool startBackground(const std::filesystem::path& lock, const std::function<void()>& work) {
    const int fd = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0 || ::ftruncate(fd, 0) != 0) {
        ::close(fd);
        return false;
    }
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        // Holds the lock from now on. What it starts stays in its group.
        ::setsid();
        g_background = true;
        if (const int null = ::open("/dev/null", O_RDWR); null >= 0) {
            for (int i = 0; i < 3; ++i) ::dup2(null, i);
            if (null > 2) ::close(null);
        }
        lowerPriority();
        try {
            work();
        } catch (...) {
        }
        ::_exit(0);
    }
    if (pid > 0) {
        const auto text = std::to_string(pid);
        if (::pwrite(fd, text.data(), text.size(), 0) < 0) ::kill(pid, SIGKILL);  // nobody could stop it
    }
    ::close(fd);
    return pid > 0;
}

void stopBackground(const std::filesystem::path& lock) noexcept {
    const int fd = ::open(lock.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        char text[24]{};
        // The lock is held, so the number is that of its process.
        if (::pread(fd, text, sizeof text - 1, 0) > 0)
            if (const auto pid = static_cast<pid_t>(std::atol(text)); pid > 1 && ::kill(-pid, SIGKILL) != 0) ::kill(pid, SIGKILL);
        (void)::flock(fd, LOCK_EX);
    }
    ::close(fd);
}

void lowerPriority() noexcept { (void)setpriority(PRIO_PROCESS, 0, 10); }

bool onBattery() {
#ifdef __APPLE__
    ProcessSpec spec;
    spec.exe = "/usr/bin/pmset";
    spec.args = {"-g", "batt"};
    spec.captureOutput = true;
    const auto r = runProcess(spec);
    return r && r->output.contains("'Battery Power'");
#else
    std::error_code ec;
    for (const auto& supply : fs::directory_iterator("/sys/class/power_supply", ec)) {
        auto is = [&](const char* name, std::string_view value) {
            const auto text = readFile(supply.path() / name);
            return text && text->starts_with(value);
        };
        // "Device": the battery of a mouse or a headset.
        if (is("type", "Battery") && is("status", "Discharging") && !is("scope", "Device")) return true;
    }
    return false;
#endif
}

}  // namespace windhover::platform
