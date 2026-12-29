// Process spawning with whole-tree cleanup (Job Objects on Windows, process
// groups on POSIX), command-line quoting and environment access.
#pragma once

#include <windhover/diag/error.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace windhover::platform {

using diag::Result;

using EnvVar = std::pair<std::string, std::string>;
using Environment = std::vector<EnvVar>;  // UTF-8, sorted by name for determinism

struct ProcessSpec {
    std::filesystem::path exe;           // absolute path, or a name resolved via PATH
    std::vector<std::string> args;       // argv[1..]; argv[0] is derived from exe
    std::optional<Environment> env;      // nullopt: inherit the parent's environment
    std::filesystem::path cwd;           // empty: inherit
    bool captureOutput = false;          // capture stdout+stderr (merged) into ProcessResult
    // runProcess only: kill the whole process tree after this long.
    std::optional<std::chrono::milliseconds> timeout;
    // runProcess only: kill it as soon as this turns true (looked at every 100 ms).
    const std::atomic<bool>* cancel = nullptr;
    // Linux: start the child (and so everything it starts) without address
    // space randomization. GCC writes objects that depend on where its
    // precompiled header was mapped, so with ASLR two builds differ.
    // Ignored elsewhere.
    bool stableAddresses = false;
    // POSIX, for one child at a time: when we are told to stop (SIGTERM), it and
    // what it started stop too. On Windows its job object always does that.
    bool stopsWithUs = false;
};

struct ProcessResult {
    int exitCode = -1;
    std::string output;     // merged stdout+stderr when captureOutput was set
    bool timedOut = false;  // killed because spec.timeout elapsed or it was cancelled
};

// Runs a process to completion inside a fresh Job Object / process group, so
// that every grandchild is killed if we exit or are cancelled.
[[nodiscard]] Result<ProcessResult> runProcess(const ProcessSpec& spec);

// Runs an interactive child (e.g. ninja) with inherited stdio. Ctrl+C is
// forwarded: the first press lets the child shut down gracefully, the second
// press terminates the whole process tree (Doc 5 §5.9).
[[nodiscard]] Result<int> runInteractive(const ProcessSpec& spec);

// An interactive child started before it may do its work: it finds the number
// of a pipe (on Windows an inherited handle) in the environment variable
// `gateVar` and waits there.
class GatedChild {
public:
    [[nodiscard]] static Result<GatedChild> start(ProcessSpec spec, const std::string& gateVar);
    GatedChild(GatedChild&& o) noexcept
        : child_(std::exchange(o.child_, -1)), gate_(std::exchange(o.gate_, -1)), job_(std::exchange(o.job_, -1)) {}
    GatedChild& operator=(GatedChild&& o) noexcept {
        std::swap(child_, o.child_);
        std::swap(gate_, o.gate_);
        std::swap(job_, o.job_);
        return *this;
    }
    // Not finished: closes the gate without the go-ahead and waits for the child to leave.
    ~GatedChild();
    // Lets the child go on and waits like runInteractive.
    [[nodiscard]] int finish();

private:
    // A process id and a descriptor; on Windows handles, with the child's job.
    GatedChild(std::intptr_t child, std::intptr_t gate, std::intptr_t job = -1) : child_(child), gate_(gate), job_(job) {}
    std::intptr_t child_ = -1, gate_ = -1, job_ = -1;
};

// Environment access (UTF-8).
[[nodiscard]] std::optional<std::string> getEnv(std::string_view name);
[[nodiscard]] Environment currentEnvironment();

// Searches PATH (and PATHEXT on Windows) for an executable.
[[nodiscard]] std::optional<std::filesystem::path> findOnPath(std::string_view name);

// Quotes one argument for a Windows command line so that CommandLineToArgvW
// (and the MSVC CRT) parse it back unchanged.
[[nodiscard]] std::string quoteArgWindows(std::string_view arg);
// Quotes one argument for /bin/sh.
[[nodiscard]] std::string quoteArgPosix(std::string_view arg);
// Quotes for the host platform's convention.
[[nodiscard]] std::string quoteArg(std::string_view arg);
[[nodiscard]] std::string joinCommandLine(const std::vector<std::string>& argv);

[[nodiscard]] unsigned hardwareConcurrency() noexcept;

// Memory this process may use, in MiB: the machine's, or its container's limit
// where that is lower (Linux cgroup v2). 0: unknown.
[[nodiscard]] std::uint64_t memoryMiB() noexcept;

// Lowers this process's CPU priority (background work that should give way).
void lowerPriority() noexcept;

// Leaves `work` to a process of its own that outlives this one, with low
// priority and without a terminal; one at a time per `lock` (a file). Only
// when no other thread runs. False: it was not started (always on Windows).
bool startBackground(const std::filesystem::path& lock, const std::function<void()>& work);
// Kills it, with everything it started, and waits until it is gone.
void stopBackground(const std::filesystem::path& lock) noexcept;

// Running on a battery that nothing charges. False when it cannot be told.
[[nodiscard]] bool onBattery();

// True when stdin is an interactive terminal (so a prompt can be answered).
[[nodiscard]] bool stdinIsTerminal() noexcept;

// Stops Windows from changing CRLF to LF in what is read from stdin.
void binaryStdin() noexcept;

// Installs a console log sink for diag: UTF-8 via WriteConsoleW on a Windows
// console (bytes through WriteFile when redirected); stdio elsewhere. Also
// enables VT processing where available. Returns true if stderr is a terminal
// that supports colors.
bool installConsoleSink();

}  // namespace windhover::platform
