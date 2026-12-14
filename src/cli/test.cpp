// `cmakeplus test`: build the selected test targets, then run them.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/testrun/testrun.hpp>

#include <algorithm>
#include <chrono>
#include <format>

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

    testrun::RunOptions ro;
    ro.jobs = o.build.jobs;
    ro.env = testrun::testEnvironment(platform::currentEnvironment(), g.meta().buildDir + "/bin");
    const bool verbose = o.build.verbose;
    ro.onResult = [verbose](const testrun::TestResult& r, std::size_t done, std::size_t total) {
        std::string detail = seconds(r.duration);
        if (r.status == testrun::Status::Failed) detail = std::format("exit code {}, {}", r.exitCode, detail);
        const int width = static_cast<int>(std::to_string(total).size());
        std::string line = std::format("[{:>{}}/{}] {} {} ({})\n", done, width, total, tag(r.status), r.name, detail);
        if (r.status != testrun::Status::Passed || verbose) line += indent(r.output);
        diag::write(diag::Stream::Out, line);
    };
    diag::info("running {} test{}", tests.size(), tests.size() == 1 ? "" : "s");
    const auto start = std::chrono::steady_clock::now();
    const auto results = testrun::run(tests, ro);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);

    std::size_t passed = 0;
    std::vector<const testrun::TestResult*> bad;
    for (const auto& r : results) {
        if (r.status == testrun::Status::Passed) ++passed;
        else bad.push_back(&r);
    }
    std::string summary = std::format("\ntest result: {}. {} passed, {} failed ({} total) in {}\n",
                                      bad.empty() ? "ok" : "FAILED", passed, bad.size(), results.size(), seconds(elapsed));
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
