#include <cmakeplus/testrun/testrun.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <atomic>
#include <format>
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

std::vector<TestResult> run(std::span<const TestCase> tests, const RunOptions& o) {
    std::vector<TestResult> results(tests.size());
    if (tests.empty()) return results;
    unsigned jobs = o.jobs ? o.jobs : platform::hardwareConcurrency();
    jobs = std::clamp<unsigned>(jobs, 1, static_cast<unsigned>(tests.size()));

    std::atomic<std::size_t> next{0};
    std::mutex reportMutex;
    std::size_t finished = 0;
    auto worker = [&] {
        while (true) {
            const std::size_t i = next.fetch_add(1);
            if (i >= tests.size()) return;
            const TestCase& tc = tests[i];
            TestResult& r = results[i];
            r.name = tc.name;
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(tc.exe);
            spec.args = tc.args;
            spec.cwd = platform::fromUtf8(tc.workingDir);
            spec.env = o.env;
            spec.captureOutput = true;
            spec.timeout = std::chrono::duration_cast<std::chrono::milliseconds>(tc.timeout);
            const auto start = std::chrono::steady_clock::now();
            auto pr = platform::runProcess(spec);
            r.duration = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            if (!pr) {
                r.status = Status::NotRun;
                r.output = pr.error().message;
            } else {
                r.exitCode = pr->exitCode;
                r.output = std::move(pr->output);
                r.status = pr->timedOut ? Status::TimedOut : pr->exitCode == 0 ? Status::Passed : Status::Failed;
            }
            std::lock_guard lock(reportMutex);
            ++finished;
            if (o.onResult) o.onResult(r, finished, tests.size());
        }
    };
    // std::thread rather than std::jthread: libc++ 18 still hides jthread.
    std::vector<std::thread> pool;
    for (unsigned j = 1; j < jobs; ++j) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
    return results;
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
