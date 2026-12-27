// `cmakeplus test`: build the selected test targets, then run them.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/testrun/history.hpp>
#include <cmakeplus/testrun/testrun.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <optional>

namespace cmakeplus::cli {

namespace {

std::string seconds(std::chrono::milliseconds d) {
    return std::format("{:.2f}s", static_cast<double>(d.count()) / 1000.0);
}

std::string indent(std::string_view text) {
    std::string out;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        if (line.ends_with('\r')) line.remove_suffix(1);
        out += "    ";
        out += line;
        out += '\n';
        start = end + 1;
    }
    return out;
}

// Finds the device or simulator that runs `platform`'s tests and names it in `runner`
// where there can be several. Returns why there is none.
std::string findDevice(const toolchain::Platform& platform, std::vector<std::string>& runner) {
    const auto output = [](const std::string& exe, std::vector<std::string> args) -> std::optional<std::string> {
        platform::ProcessSpec spec;
        spec.exe = platform::fromUtf8(exe);
        spec.args = std::move(args);
        spec.captureOutput = true;
        spec.timeout = std::chrono::seconds(60);
        auto r = platform::runProcess(spec);
        if (!r || r->exitCode != 0) return std::nullopt;
        return std::move(r->output);
    };
    if (runner.size() == 2 && runner.front() == "__adb-run") {
        const auto abis = output(runner[1], {"shell", "getprop", "ro.product.cpu.abilist"});
        if (!abis) return "connect an Android device, or start an emulator";
        const std::string_view abi = platform.arch == "aarch64" ? "arm64-v8a" : platform.arch == "arm" ? "armeabi-v7a" : std::string_view(platform.arch);
        // "x86_64,arm64-v8a"; "x86" is not "x86_64".
        if (std::format(",{},", abis->substr(0, abis->find_first_of("\r\n"))).find(std::format(",{},", abi)) == std::string::npos)
            return std::format("the connected Android device runs {}, not {}", abis->substr(0, abis->find_first_of("\r\n")), abi);
    }
    if (platform.simulator && runner.back() == "booted") {
        const auto list = output(runner.front(), {"simctl", "list", "devices", "booted"});
        const std::string_view system = platform.os == "ios" ? "-- iOS" : platform.os == "tvos" ? "-- tvOS" : platform.os == "watchos" ? "-- watchOS" : "-- visionOS";
        // "-- iOS 18.5 --", then "    iPhone 16 (4A1C...) (Booted)".
        const auto section = list ? list->find(system) : std::string::npos;
        const auto end = section == std::string::npos ? section : std::min(list->find("\n--", section), list->size());
        const auto booted = section == std::string::npos ? section : list->find(") (Booted)", section);
        if (booted >= end) return "start a simulator, for example with `xcrun simctl boot <name>`";
        const auto open = list->rfind('(', booted);
        runner.back() = list->substr(open + 1, booted - open - 1);
    }
    return {};
}

std::string_view tag(testrun::Status st) {
    switch (st) {
        case testrun::Status::Passed: return "PASS   ";
        case testrun::Status::Failed: return "FAIL   ";
        case testrun::Status::TimedOut: return "TIMEOUT";
        case testrun::Status::NotRun: return "NOT RUN";
    }
    return "?";
}

}  // namespace

int cmdTest(Session& s, const TestOptions& o) {
    const auto names = model::configNames(*s.manifest);
    const std::string config = o.build.config.value_or(names.front());
    if (!o.noBuild && !o.list)
        if (const int rc = buildHostTools(s, config, o.build); rc != kOk) return rc;
    auto p = prepare(s, config);
    if (!p) return kUsage;
    const graph::Graph& g = *p->graph;

    testrun::Filter filter{o.build.targets, o.labels, o.excludeLabels};
    if (auto bad = testrun::unknownNames(g, filter); !bad.empty()) {
        std::vector<std::string> tests;
        for (const auto& t : g.targets())
            if (t.test) tests.push_back(t.name);
        for (const auto& n : bad) {
            const auto ts = g.targets();
            const bool isTarget = std::ranges::any_of(ts, [&](const graph::TargetInfo& t) { return t.name == n; });
            diag::Error e = diag::makeError(
                "E0201", isTarget ? std::format("'{}' is not a test target", n) : std::format("unknown test '{}'", n));
            if (isTarget) e.help.push_back("set type = \"test\" on the target to run it with `cmakeplus test`");
            else if (auto d = diag::didYouMean(n, tests)) e.help.push_back(std::format("did you mean '{}'?", *d));
            s.report(e);
        }
        return kUsage;
    }
    auto tests = testrun::collect(g, filter, o.extraArgs);
    if (o.build.targets.empty()) {
        // In a workspace member (or with default_members): only those tests.
        if (const auto scope = defaultTargets(s); !scope.empty())
            std::erase_if(tests, [&](const testrun::TestCase& c) { return std::ranges::find(scope, c.name) == scope.end(); });
    }

    if (o.list) {
        for (const auto& t : tests) {
            std::string labels;
            for (const auto& l : t.labels) labels += (labels.empty() ? " [" : ", ") + l;
            if (!labels.empty()) labels += "]";
            diag::write(diag::Stream::Out, std::format("{}{}\n", t.name, labels));
        }
        return kOk;
    }
    if (tests.empty()) {
        diag::info("no tests to run");
        return kOk;
    }

    if (!o.noBuild) {
        std::vector<std::string> outputs;
        for (const auto& t : g.targets())
            if (std::ranges::any_of(tests, [&](const testrun::TestCase& c) { return c.name == t.name; }))
                for (auto out : t.outputs) outputs.push_back(g.artifact(out).path);
        if (const int rc = buildOutputs(s, *p, config, o.build, std::move(outputs)); rc != kOk) return rc;
    }

    const auto platform = p->toolchain->platform();
    if (auto runner = platform.runner; !platform.runnable || !runner.empty()) {
        const std::string missing = platform.runnable ? findDevice(platform, runner)
                                                      : std::format("install an emulator, or set runner in [platform.{}]", platform.name);
        if (!missing.empty()) {
            diag::Error e = diag::makeError("E3012", std::format("the tests are built, but nothing here runs programs for {}", platform.name));
            e.help.push_back(missing);
            s.report(e);
            return kTestsFailed;
        }
        if (runner.front().starts_with("__"))  // an internal command of this program
            if (auto self = platform::executablePath()) runner.insert(runner.begin(), platform::toUtf8(*self));
        for (auto& t : tests) t.runner = runner;
    }
    testrun::RunOptions ro;
    ro.jobs = o.build.jobs;
    ro.env = testrun::testEnvironment(platform::currentEnvironment(), g.meta().buildDir + "/bin");
    const std::filesystem::path historyFile = platform::fromUtf8(g.meta().buildDir) / "tests.txt";
    auto history = testrun::History::load(historyFile);
    for (auto& t : tests) history.apply(t);

    // A pass stands while nothing the test declares as its inputs changed.
    // Tests named on the command line always run.
    const auto passKeys = [&](std::span<const testrun::TestCase> of) {
        std::vector<std::string> keys(of.size());
        platform::forEachRange(of.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) keys[i] = testrun::passKey(of[i], *ro.env);
        }, 1);
        return keys;
    };
    std::vector<testrun::TestResult> reused;
    auto keys = passKeys(tests);
    if (!o.rerun && o.build.targets.empty()) {
        std::vector<testrun::TestCase> left;
        std::vector<std::string> leftKeys;
        for (std::size_t i = 0; i < tests.size(); ++i) {
            if (history.passStands(tests[i], keys[i])) {
                testrun::TestResult r;
                r.name = tests[i].name;
                r.status = testrun::Status::Passed;
                r.exitCode = 0;
                r.reused = true;
                reused.push_back(std::move(r));
            } else {
                left.push_back(std::move(tests[i]));
                leftKeys.push_back(std::move(keys[i]));
            }
        }
        tests = std::move(left);
        keys = std::move(leftKeys);
        if (!reused.empty())
            diag::info("{} test{} unchanged since {} last pass (--rerun runs them too)", reused.size(),
                       reused.size() == 1 ? "" : "s", reused.size() == 1 ? "its" : "their");
    }
    const bool verbose = o.build.verbose;
    ro.onResult = [verbose](const testrun::TestResult& r, std::size_t done, std::size_t total) {
        std::string detail = seconds(r.duration);
        if (r.status == testrun::Status::Failed) detail = std::format("exit code {}, {}", r.exitCode, detail);
        const int width = static_cast<int>(std::to_string(total).size());
        std::string line = std::format("[{:>{}}/{}] {} {} ({})\n", done, width, total, tag(r.status), r.name, detail);
        if (r.status != testrun::Status::Passed || verbose) line += indent(r.output);
        diag::write(diag::Stream::Out, line);
    };
    if (!tests.empty()) diag::info("running {} test{}", tests.size(), tests.size() == 1 ? "" : "s");
    const auto start = std::chrono::steady_clock::now();
    auto results = testrun::run(tests, ro);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);

    // An input that changed during the run may or may not have been seen.
    // With extra arguments (a filter, say) time and result say little about the test.
    if (o.extraArgs.empty()) {
        const auto keysAfter = passKeys(tests);
        for (std::size_t i = 0; i < tests.size(); ++i)
            history.record(tests[i], results[i], keys[i] == keysAfter[i] ? keys[i] : std::string());
        if (auto w = history.save(historyFile); !w) diag::debug("{}", w.error().message);
    }
    const std::size_t ran = results.size();
    results.insert(results.end(), std::make_move_iterator(reused.begin()), std::make_move_iterator(reused.end()));

    std::size_t passed = 0;
    std::vector<const testrun::TestResult*> bad;
    for (const auto& r : results) {
        if (r.status == testrun::Status::Passed) ++passed;
        else bad.push_back(&r);
    }
    std::string summary = std::format("\ntest result: {}. {} passed{}, {} failed ({} total) in {}\n", bad.empty() ? "ok" : "FAILED", passed,
                                      ran == results.size() ? "" : std::format(" ({} unchanged, not run)", results.size() - ran),
                                      bad.size(), results.size(), seconds(elapsed));
    for (const auto* r : bad) summary += std::format("    {} ({})\n", r->name, testrun::toString(r->status));
    diag::write(diag::Stream::Out, summary);

    if (o.junit) {
        const auto path = std::filesystem::absolute(*o.junit);
        if (auto w = platform::atomicWrite(path, testrun::junitXml(s.manifest->project.name.value, results)); !w) {
            s.report(w.error());
            return kInternal;
        }
    }
    return bad.empty() ? kOk : kTestsFailed;
}

}  // namespace cmakeplus::cli
