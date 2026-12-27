#include <cmakeplus/testrun/testrun.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <mutex>
#include <thread>

namespace cmakeplus::testrun {

namespace {

bool hasAny(const std::vector<std::string>& have, const std::vector<std::string>& want) {
    return std::ranges::any_of(want, [&](const std::string& w) { return std::ranges::find(have, w) != have.end(); });
}

std::string xmlEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:
                // XML 1.0 forbids most control characters; drop them.
                if (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\r' && c != '\t') continue;
                out += c;
        }
    }
    return out;
}

std::string seconds(std::chrono::milliseconds d) { return std::format("{:.3f}", static_cast<double>(d.count()) / 1000.0); }

}  // namespace

std::string_view toString(Status s) noexcept {
    switch (s) {
        case Status::Passed: return "passed";
        case Status::Failed: return "failed";
        case Status::TimedOut: return "timed out";
        case Status::NotRun: return "not run";
    }
    return "?";
}

std::vector<TestCase> collect(const graph::Graph& g, const Filter& f, const std::vector<std::string>& extraArgs) {
    std::vector<TestCase> out;
    for (const auto& t : g.targets()) {
        if (!t.test) continue;
        if (!f.names.empty() && std::ranges::find(f.names, t.name) == f.names.end()) continue;
        if (!f.labels.empty() && !hasAny(t.test->labels, f.labels)) continue;
        if (hasAny(t.test->labels, f.excludeLabels)) continue;
        TestCase c;
        c.name = t.name;
        c.exe = g.artifact(t.primaryOutput).path;
        c.args = t.test->args;
        c.args.insert(c.args.end(), extraArgs.begin(), extraArgs.end());
        c.workingDir = t.test->workingDir;
        c.timeout = std::chrono::seconds(t.test->timeoutSeconds);
        c.labels = t.test->labels;
        c.parallelCases = t.test->parallelCases;
        c.inputs = t.test->inputs;
        for (const auto o : t.outputs)
            if (o.v != t.primaryOutput.v) c.runtimeFiles.push_back(g.artifact(o).path);
        out.push_back(std::move(c));
    }
    return out;
}

std::vector<std::string> unknownNames(const graph::Graph& g, const Filter& f) {
    std::vector<std::string> bad;
    for (const auto& n : f.names) {
        const auto ts = g.targets();
        auto it = std::ranges::find_if(ts, [&](const graph::TargetInfo& t) { return t.name == n && t.test; });
        if (it == ts.end()) bad.push_back(n);
    }
    return bad;
}

namespace {

enum class Framework : std::uint8_t { Other, GoogleTest, Catch2 };

// Read from the program's own strings: the variables and options that split a run.
Framework frameworkOf(const std::string& exe) {
    const auto bytes = platform::readFile(platform::fromUtf8(exe));
    if (!bytes) return Framework::Other;
    const auto has = [&](std::string_view s) {
        return std::search(bytes->begin(), bytes->end(), std::boyer_moore_horspool_searcher(s.begin(), s.end())) != bytes->end();
    };
    if (has("shard-index") && has("Catch2")) return Framework::Catch2;
    if (has("GTEST_TOTAL_SHARDS") || has("InitGoogleTest")) return Framework::GoogleTest;  // static or shared library
    return Framework::Other;
}

// Parts would overwrite each other's report, or the user splits the run already.
bool mayBeSplit(const TestCase& tc, const platform::Environment& env) {
    for (const std::string& a : tc.args)
        if (a.starts_with("--gtest_output") || a.starts_with("--gtest_list") || a.starts_with("--shard") || a.starts_with("-o") ||
            a.starts_with("--out") || a.starts_with("--list") || a.contains("::out="))
            return false;
    return std::ranges::none_of(env, [](const platform::EnvVar& e) {
        return e.first == "GTEST_OUTPUT" || e.first == "GTEST_TOTAL_SHARDS" || e.first == "BAZEL_TEST";
    });
}

struct Part {
    std::size_t test = 0;
    unsigned index = 0;
    std::chrono::milliseconds expected{0};
    bool urgent = false;
};

struct TestState {
    Framework framework = Framework::Other;
    unsigned parts = 1;
    unsigned left = 1;
    std::optional<std::chrono::steady_clock::time_point> start;
    std::vector<TestResult> results;  // one per part
};

// Takes the part to run next: a long one as soon as the rest would no longer
// fill the time it takes, else the first in line.
Part takeNext(std::vector<Part>& waiting, unsigned jobs) {
    auto longest = waiting.begin();
    std::chrono::milliseconds total{0};
    for (auto it = waiting.begin(); it != waiting.end(); ++it) {
        total += it->expected;
        if (it->expected > longest->expected) longest = it;
    }
    const auto pick = longest->expected * jobs >= total ? longest : waiting.begin();
    const Part p = *pick;
    waiting.erase(pick);
    return p;
}

TestResult runPart(const TestCase& tc, const TestState& st, unsigned index, const platform::Environment& env, const std::atomic<bool>* cancel) {
    TestResult r;
    r.name = tc.name;
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(tc.exe);
    spec.args = tc.args;
    if (!tc.runner.empty()) {
        spec.exe = platform::fromUtf8(tc.runner.front());
        spec.args.insert(spec.args.begin(), tc.exe);
        spec.args.insert(spec.args.begin(), tc.runner.begin() + 1, tc.runner.end());
    }
    if (!tc.enteredFile.empty())
        if (const auto self = platform::executablePath()) {
            spec.args.insert(spec.args.begin(), {"__footprint", tc.enteredFile, tc.exe});
            spec.exe = *self;
        }
    spec.cwd = platform::fromUtf8(tc.workingDir);
    spec.env = env;
    spec.captureOutput = true;
    spec.cancel = cancel;
    spec.timeout = std::chrono::duration_cast<std::chrono::milliseconds>(tc.timeout);
    std::string how;
    if (st.parts > 1 && st.framework == Framework::GoogleTest) {
        const std::string count = std::to_string(st.parts), i = std::to_string(index);
        spec.env->emplace_back("GTEST_TOTAL_SHARDS", count);
        spec.env->emplace_back("GTEST_SHARD_INDEX", i);
        how = std::format("GTEST_TOTAL_SHARDS={} GTEST_SHARD_INDEX={}", count, i);
    } else if (st.parts > 1) {
        spec.args.insert(spec.args.end(), {"--shard-count", std::to_string(st.parts), "--shard-index", std::to_string(index)});
        // A part may have no cases, or only skipped ones. The first part has one
        // if any has, so it still tells when the whole run has none.
        if (index > 0) spec.args.push_back("--allow-running-no-tests");
        how = std::format("--shard-count {} --shard-index {}", st.parts, index);
    }
    const auto start = std::chrono::steady_clock::now();
    auto pr = platform::runProcess(spec);
    r.duration = r.work = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    if (!pr) {
        r.status = Status::NotRun;
        r.output = pr.error().message;
        return r;
    }
    r.exitCode = pr->exitCode;
    r.output = std::move(pr->output);
    r.status = pr->timedOut ? Status::TimedOut : pr->exitCode == 0 ? Status::Passed : Status::Failed;
    if (!how.empty() && r.status != Status::Passed)
        r.output = std::format("part {} of {} of the test cases ({}):\n{}", index + 1, st.parts, how, r.output);
    return r;
}

// The result of a test from its parts: that of the first one that did not
// pass, with the output of all that did not.
TestResult merge(std::vector<TestResult>& parts) {
    if (parts.size() == 1) return std::move(parts.front());
    const auto bad = std::ranges::find_if(parts, [](const TestResult& p) { return p.status != Status::Passed; });
    TestResult r;
    r.name = parts.front().name;
    r.status = bad == parts.end() ? Status::Passed : bad->status;
    r.exitCode = bad == parts.end() ? 0 : bad->exitCode;
    for (const auto& p : parts) {
        r.work += p.work;
        if (r.status == Status::Passed || p.status != Status::Passed) r.output += p.output;
    }
    return r;
}

}  // namespace

std::vector<TestResult> run(std::span<const TestCase> tests, const RunOptions& o) {
    using std::chrono::milliseconds;
    std::vector<TestResult> results(tests.size());
    if (tests.empty()) return results;
    const unsigned jobs = o.jobs ? o.jobs : platform::hardwareConcurrency();
    const platform::Environment env = o.env ? *o.env : platform::currentEnvironment();

    // A process per 100 ms of work at least, and more parts than jobs, since
    // the cases in them do not take equally long.
    constexpr milliseconds kPart{100};
    std::vector<TestState> states(tests.size());
    std::vector<Part> waiting;
    for (std::size_t i = 0; i < tests.size(); ++i) {
        const TestCase& tc = tests[i];
        TestState& st = states[i];
        const milliseconds expected = tc.lastDuration.value_or(milliseconds(0));
        if (tc.parallelCases && tc.runner.empty() && jobs > 1 && (!tc.lastDuration || expected >= 2 * kPart) && mayBeSplit(tc, env)) {
            st.framework = frameworkOf(tc.exe);
            if (st.framework != Framework::Other)
                st.parts = tc.lastDuration ? static_cast<unsigned>(std::min<std::int64_t>(expected / kPart, 2LL * jobs)) : jobs;
        }
        st.left = st.parts;
        st.results.resize(st.parts);
        for (unsigned k = 0; k < st.parts; ++k) waiting.push_back({i, k, expected / st.parts, tc.urgent});
    }
    std::ranges::stable_sort(waiting, [](const Part& a, const Part& b) {
        return a.urgent != b.urgent ? a.urgent : a.expected > b.expected;
    });

    std::mutex mutex;  // waiting, states, results and onResult
    std::size_t finished = 0;
    struct Place {  // held while a process runs
        std::counting_semaphore<>* of;
        explicit Place(std::counting_semaphore<>* s) : of(s) {
            if (of) of->acquire();
        }
        ~Place() {
            if (of) of->release();
        }
        Place(const Place&) = delete;
        Place& operator=(const Place&) = delete;
    };
    auto worker = [&] {
        while (true) {
            const Place place(o.places);
            std::unique_lock lock(mutex);
            if (waiting.empty() || (o.cancel && *o.cancel)) return;
            const Part part = takeNext(waiting, jobs);
            const TestCase& tc = tests[part.test];
            TestState& st = states[part.test];
            if (!st.start) st.start = std::chrono::steady_clock::now();
            lock.unlock();
            TestResult r = runPart(tc, st, part.index, env, o.cancel);
            lock.lock();
            st.results[part.index] = std::move(r);
            if (--st.left > 0) continue;
            // Catch2 exits with 4 when all cases of the first part are skipped,
            // though others ran: only the undivided run can tell.
            const bool onlySkipped = st.framework == Framework::Catch2 && st.parts > 1 && st.results[0].exitCode == 4 &&
                                     std::all_of(st.results.begin() + 1, st.results.end(), [](const TestResult& p) { return p.status == Status::Passed; });
            if (onlySkipped) {
                st.parts = 1;
                lock.unlock();
                r = runPart(tc, st, 0, env, o.cancel);
                lock.lock();
                st.results.assign(1, std::move(r));
            }
            TestResult& out = results[part.test];
            out = merge(st.results);
            out.duration = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - *st.start);
            ++finished;
            if (o.onResult) o.onResult(out, finished, tests.size());
        }
    };
    // std::thread rather than std::jthread: libc++ 18 still hides jthread.
    std::vector<std::thread> pool;
    const auto threads = std::min<std::size_t>(jobs, waiting.size());
    for (std::size_t j = 1; j < threads; ++j) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
    return results;
}

std::vector<std::size_t> earlyTests(std::span<const TestCase> tests, unsigned jobs) {
    using std::chrono::milliseconds;
    milliseconds total{0};
    for (const auto& t : tests) total += t.lastDuration.value_or(milliseconds(0));
    // Half of what each core would get if the work could be split evenly.
    const milliseconds longOne = std::max(milliseconds(1000), total / (2 * std::max(1u, jobs)));
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < tests.size(); ++i)
        if (tests[i].failedLast || tests[i].lastDuration.value_or(milliseconds(0)) >= longOne) out.push_back(i);
    if (out.size() == tests.size()) out.clear();
    return out;
}

platform::Environment testEnvironment(const platform::Environment& base, std::string_view binDir) {
    platform::Environment env = base;
#if defined(_WIN32)
    std::string systemRoot = "C:\\Windows";
    for (const auto& [k, v] : base)
        if (fp::asciiLower(k) == "systemroot") systemRoot = v;
    std::string nativeBin(binDir);
    std::ranges::replace(nativeBin, '/', '\\');
    const std::string path = std::format("{};{}\\System32;{};{}\\System32\\Wbem", nativeBin, systemRoot, systemRoot, systemRoot);
    std::erase_if(env, [](const platform::EnvVar& e) { return fp::asciiLower(e.first) == "path"; });
    env.emplace_back("PATH", path);
    std::ranges::sort(env, [](const auto& a, const auto& b) { return fp::asciiLower(a.first) < fp::asciiLower(b.first); });
#else
    (void)binDir;
#endif
    return env;
}

std::string junitXml(std::string_view suite, std::span<const TestResult> results) {
    std::size_t failures = 0, errors = 0;
    std::chrono::milliseconds total{0};
    for (const auto& r : results) {
        if (r.status == Status::Failed || r.status == Status::TimedOut) ++failures;
        if (r.status == Status::NotRun) ++errors;
        total += r.duration;
    }
    std::string x = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    x += std::format("<testsuites tests=\"{}\" failures=\"{}\" errors=\"{}\" time=\"{}\">\n", results.size(), failures,
                     errors, seconds(total));
    x += std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" errors=\"{}\" time=\"{}\">\n",
                     xmlEscape(suite), results.size(), failures, errors, seconds(total));
    for (const auto& r : results) {
        x += std::format("    <testcase classname=\"{}\" name=\"{}\" time=\"{}\"", xmlEscape(suite), xmlEscape(r.name),
                         seconds(r.duration));
        if (r.reused) {
            x += "><properties><property name=\"reused\" value=\"true\"/></properties></testcase>\n";
            continue;
        }
        if (r.status == Status::Passed) {
            x += "/>\n";
            continue;
        }
        x += ">\n";
        if (r.status == Status::NotRun)
            x += std::format("      <error message=\"{}\"/>\n", xmlEscape(r.output));
        else if (r.status == Status::TimedOut)
            x += "      <failure message=\"timed out\"/>\n";
        else
            x += std::format("      <failure message=\"exit code {}\"/>\n", r.exitCode);
        if (r.status != Status::NotRun && !r.output.empty())
            x += std::format("      <system-out>{}</system-out>\n", xmlEscape(r.output));
        x += "    </testcase>\n";
    }
    x += "  </testsuite>\n</testsuites>\n";
    return x;
}

}  // namespace cmakeplus::testrun
