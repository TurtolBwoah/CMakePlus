// Runs the user's tests: the executables of type = "test" targets
// (Doc 4 §4.C.5). Tests run in parallel, each in its own process tree with a
// timeout; output is captured and shown for failures.
#pragma once

#include <cmakeplus/graph/graph.hpp>
#include <cmakeplus/platform/process.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <semaphore>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::testrun {

struct TestCase {
    std::string name;  // target name
    std::string exe;   // absolute path
    std::vector<std::string> args;
    std::vector<std::string> runner{};  // the command that starts it (an emulator); empty: directly
    std::string workingDir;  // absolute
    std::chrono::seconds timeout{model::TestSpec::kDefaultTimeoutSeconds};
    std::vector<std::string> labels;
    bool parallelCases = false;
    std::optional<std::vector<std::string>> inputs;  // absolute files and folders it reads
    std::string enteredFile{};  // the run adds the functions it enters to this file (runWithBreakpoints)
    std::vector<std::string> runtimeFiles;           // the target's outputs besides the program, absolute
    // From the History:
    std::optional<std::chrono::milliseconds> lastDuration;  // process time of the last run, all parts together
    bool failedLast = false;
    bool urgent = false;  // failed last time, or its program is new or changed: run early
};

struct Filter {
    std::vector<std::string> names;          // exact target names; empty = all
    std::vector<std::string> labels;         // keep tests with any of these; empty = all
    std::vector<std::string> excludeLabels;  // drop tests with any of these
};

// The tests of `g` that pass `f`, in graph (dependency, then declaration) order.
// `extraArgs` are appended to every test's own args.
[[nodiscard]] std::vector<TestCase> collect(const graph::Graph& g, const Filter& f,
                                            const std::vector<std::string>& extraArgs = {});

// Names in `f.names` that are not test targets of `g`.
[[nodiscard]] std::vector<std::string> unknownNames(const graph::Graph& g, const Filter& f);

enum class Status : std::uint8_t { Passed, Failed, TimedOut, NotRun };
[[nodiscard]] std::string_view toString(Status s) noexcept;

struct TestResult {
    std::string name;
    Status status = Status::NotRun;
    int exitCode = -1;
    std::chrono::milliseconds duration{0};
    std::string output;  // merged stdout+stderr, or the reason it did not run
    std::chrono::milliseconds work{0};  // the time of its processes added up (> duration when split)
    bool reused = false;  // not run: an earlier pass stands
};

struct RunOptions {
    unsigned jobs = 0;  // 0: number of hardware threads
    // Environment for the tests (nullopt: inherit). See testEnvironment().
    std::optional<platform::Environment> env;
    // Called once per finished test, serialized, with (result, finishedCount, total).
    std::function<void(const TestResult&, std::size_t, std::size_t)> onResult;
    // Shared by runs at the same time: together they run as many processes as it has places.
    std::counting_semaphore<>* places = nullptr;
    // Once true, running tests are stopped and no more are started.
    const std::atomic<bool>* cancel = nullptr;
};

// Runs every test; results are returned in the order of `tests`. Long tests
// start early enough not to be waited for at the end; the others go urgent
// first. A test with parallelCases whose program uses GoogleTest or Catch2 3
// runs as several processes, each with its share of the test cases.
[[nodiscard]] std::vector<TestResult> run(std::span<const TestCase> tests, const RunOptions& o);

// Which tests to build and start before the rest is built: those that failed
// last time, whose result is waited for, and those that take so long that the
// whole run would wait for them. Indices into `tests`; empty when it would be all.
[[nodiscard]] std::vector<std::size_t> earlyTests(std::span<const TestCase> tests, unsigned jobs);

// The environment tests run in. On Windows, PATH is reduced to the output
// `binDir` and the system directories so that a test cannot pass against an
// unrelated DLL found on the user's PATH (Doc 9, Doc 5 §5.12). Elsewhere the
// environment is inherited unchanged.
[[nodiscard]] platform::Environment testEnvironment(const platform::Environment& base, std::string_view binDir);

// A JUnit XML report (the subset CI systems read).
[[nodiscard]] std::string junitXml(std::string_view suite, std::span<const TestResult> results);

}  // namespace cmakeplus::testrun
