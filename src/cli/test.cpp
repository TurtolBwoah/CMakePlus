// `wind test`: build the selected test targets, then run them.
#include "cli.hpp"

#include <windhover/cache/cache.hpp>
#include <windhover/cache/remote.hpp>
#include <windhover/diag/log.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/model/model.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/testrun/footprint.hpp>
#include <windhover/testrun/history.hpp>
#include <windhover/testrun/testrun.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <format>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <semaphore>

namespace windhover::cli {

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

// Passes that this or another machine left in Windhover's cache.
class SharedPasses {
public:
    explicit SharedPasses(const graph::Graph& g) {
        if (!g.meta().ownCache) return;
        if (const auto dir = cache::defaultRoot()) store_.emplace(*dir);
        if (!store_) return;
        root_ = g.meta().cachePortable ? g.meta().root : std::string();
        if (!g.meta().cacheRemote.empty() && !exec::detail::remoteRecentlyDown(store_->root()))
            remote_.emplace(g.meta().cacheRemote, platform::getEnv("WINDHOVER_CACHE_TOKEN").value_or(""), g.meta().cacheRemoteWritable);
    }
    // What passKeys() makes the shared keys relative to; nullopt without a cache.
    [[nodiscard]] const std::optional<std::string>& root() const { return root_; }

    // The time that the tests with these keys took when they passed, where known.
    std::vector<std::optional<std::chrono::milliseconds>> find(std::span<const testrun::PassKeys> keys,
                                                               const std::function<bool(std::size_t)>& wanted) {
        std::vector<std::optional<std::chrono::milliseconds>> out(keys.size());
        if (!store_) return out;
        const std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < keys.size(); ++i) {
            if (!keys[i].shared || !wanted(i)) continue;
            std::optional<std::string> ms;
            if (const auto r = store_->getAction(*keys[i].shared); r && r->outputs.size() == 1) ms = store_->contentOf(r->outputs.front());
            if (!ms && remote_ && !remote_->failed())
                if (const auto r = remote_->getAction(*keys[i].shared); r && r->outputs.size() == 1) {
                    ms = remote_->contentOf(r->outputs.front());
                    if (ms) keep(*keys[i].shared, *ms);
                }
            std::int64_t n = 0;
            if (ms && std::from_chars(ms->data(), ms->data() + ms->size(), n).ec == std::errc()) out[i] = std::chrono::milliseconds(n);
        }
        return out;
    }

    void store(const testrun::PassKeys& keys, std::chrono::milliseconds work) {
        if (!store_ || !keys.shared) return;
        const std::lock_guard lock(mutex_);
        const std::string ms = std::to_string(work.count());
        keep(*keys.shared, ms);
        if (!remote_ || !remote_->writable() || remote_->failed()) return;
        if (auto f = remote_->putFile(kName, ms, false))
            if (!remote_->putAction(*keys.shared, cache::RemoteResult{{std::move(*f)}, 0, {}})) diag::debug("cache: {}", remote_->lastError());
    }

private:
    static constexpr const char* kName = "windhover-test-pass";
    void keep(const fp::Hash256& key, const std::string& ms) {
        if (auto o = store_->putOutput(kName, ms, false)) (void)store_->putAction(key, cache::ActionResult{{std::move(*o)}, {}, 0});
    }

    std::mutex mutex_;
    std::optional<cache::Store> store_;
    std::optional<cache::Remote> remote_;
    std::optional<std::string> root_;
};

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

std::optional<std::vector<std::string>> programRunner(const Session& s, const toolchain::Platform& platform) {
    auto runner = platform.runner;
    if (platform.runnable && runner.empty()) return runner;
    const std::string missing = platform.runnable ? findDevice(platform, runner)
                                                  : std::format("install an emulator, or set runner in [platform.{}]", platform.name);
    if (!missing.empty()) {
        diag::Error e = diag::makeError("E3012", std::format("the build is done, but nothing here runs programs for {}", platform.name));
        e.help.push_back(missing);
        s.report(e);
        return std::nullopt;
    }
    if (runner.front().starts_with("__"))  // an internal command of this program
        if (auto self = platform::executablePath()) runner.insert(runner.begin(), platform::toUtf8(*self));
    return runner;
}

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
            if (isTarget) e.help.push_back("set type = \"test\" on the target to run it with `wind test`");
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

    const std::filesystem::path historyFile = platform::fromUtf8(g.meta().buildDir) / "tests.txt";
    auto history = testrun::History::load(historyFile);
    const auto platform = p->toolchain->platform();
    const std::size_t total = tests.size();
    const unsigned jobs = o.build.jobs ? o.build.jobs : platform::hardwareConcurrency();
    testrun::RunOptions ro;
    ro.jobs = jobs;
    ro.env = testrun::testEnvironment(platform::currentEnvironment(), g.meta().buildDir + "/bin");
    std::counting_semaphore<> places(jobs);
    ro.places = &places;

    // A pass stands while nothing the test declares as its inputs changed, or
    // when Windhover's cache has one of the same program and inputs.
    // Tests named on the command line always run.
    SharedPasses shared(g);
    const auto passKeys = [&](std::span<const testrun::TestCase> of) {
        std::vector<testrun::PassKeys> keys(of.size());
        platform::forEachRange(of.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) keys[i] = testrun::passKeys(of[i], *ro.env, shared.root());
        }, 1);
        return keys;
    };
    const bool verbose = o.build.verbose;
    std::atomic<std::size_t> finished = 0;
    ro.onResult = [&, verbose](const testrun::TestResult& r, std::size_t, std::size_t) {
        std::string detail = seconds(r.duration);
        if (r.status == testrun::Status::Failed) detail = std::format("exit code {}, {}", r.exitCode, detail);
        const int width = static_cast<int>(std::to_string(total).size());
        std::string line = std::format("[{:>{}}/{}] {} {} ({})\n", ++finished, width, total, tag(r.status), r.name, detail);
        if (r.status != testrun::Status::Passed || verbose) line += indent(r.output);
        diag::write(diag::Stream::Out, line);
    };

    std::mutex mutex;  // history, results and reused: two groups of tests can run at the same time
    std::vector<testrun::TestResult> results, reused;
    std::vector<std::pair<std::string, std::string>> entered;  // tests with a new footprint, and their PassKeys::rest
    std::optional<std::chrono::steady_clock::time_point> start;
    // What a test entered, for those that say what they read and do not run elsewhere.
    testrun::Footprints footprints(g);
    const auto footprintFile = [&](const std::string& test) { return platform::fromUtf8(g.meta().buildDir) / "footprints" / platform::fromUtf8(test); };
    struct Group {
        std::vector<testrun::TestCase> tests;
        std::vector<testrun::PassKeys> keys;
    };
    // Leaves out the tests whose pass stands.
    const auto select = [&](std::vector<testrun::TestCase> group) {
        auto keys = passKeys(group);
        if (o.rerun || !o.build.targets.empty()) return Group{std::move(group), std::move(keys)};
        const std::lock_guard lock(mutex);
        enum class Pass : std::uint8_t { None, Unchanged, Elsewhere, Untouched };
        std::vector<Pass> pass(group.size(), Pass::None);
        for (std::size_t i = 0; i < group.size(); ++i)
            if (history.passStands(group[i], keys[i].local)) pass[i] = Pass::Unchanged;
        const auto found = shared.find(keys, [&](std::size_t i) { return pass[i] == Pass::None; });
        std::map<std::size_t, testrun::Footprint> before;
        std::vector<std::string> programs;
        for (std::size_t i = 0; i < group.size(); ++i) {
            if (found[i]) pass[i] = Pass::Elsewhere;
            if (pass[i] != Pass::None || keys[i].rest.empty() || !history.passedLast(group[i])) continue;
            auto f = testrun::Footprint::load(footprintFile(group[i].name));
            if (f.state.empty() || f.rest != keys[i].rest) continue;
            before.emplace(i, std::move(f));
            programs.push_back(group[i].name);
        }
        footprints.load(programs);
        platform::forEachRange(group.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i)
                if (const auto f = before.find(i); f != before.end() && footprints.stateOf(group[i].name, f->second.functions) == f->second.state)
                    pass[i] = Pass::Untouched;
        }, 1);
        Group left;
        std::array<std::size_t, 4> counts{};
        for (std::size_t i = 0; i < group.size(); ++i) {
            ++counts[static_cast<std::size_t>(pass[i])];
            if (pass[i] == Pass::None) {
                left.tests.push_back(std::move(group[i]));
                left.keys.push_back(std::move(keys[i]));
                continue;
            }
            testrun::TestResult r;
            r.name = group[i].name;
            r.status = testrun::Status::Passed;
            r.exitCode = 0;
            r.reused = true;
            if (pass[i] != Pass::Unchanged) {
                r.work = found[i] ? *found[i] : group[i].lastDuration.value_or(std::chrono::milliseconds(0));
                history.record(group[i], r, keys[i].local);
            }
            ++finished;
            reused.push_back(std::move(r));
        }
        const auto say = [&](Pass why, std::string_view one, std::string_view many) {
            if (const auto n = counts[static_cast<std::size_t>(why)]) diag::info("{} test{} (--rerun runs {} too)", n, n == 1 ? one : many, n == 1 ? "it" : "them");
        };
        say(Pass::Unchanged, " unchanged since its last pass", "s unchanged since their last pass");
        say(Pass::Elsewhere, " passed before with the same program and inputs, says the cache", "s passed before with the same programs and inputs, says the cache");
        say(Pass::Untouched, " does not run any code that changed since its last pass", "s do not run any code that changed since their last pass");
        return left;
    };
    const auto runGroup = [&](Group group) {
        if (group.tests.empty()) return;
        diag::info("running {} test{}", group.tests.size(), group.tests.size() == 1 ? "" : "s");
        {
            const std::lock_guard lock(mutex);
            if (!start) start = std::chrono::steady_clock::now();
        }
        for (std::size_t i = 0; i < group.tests.size(); ++i) {
            auto& t = group.tests[i];
            if (group.keys[i].rest.empty() || !o.extraArgs.empty() || !t.runner.empty() || !footprints.usable(t.name)) continue;
            std::error_code ec;
            std::filesystem::create_directories(footprintFile(t.name).parent_path(), ec);
            t.enteredFile = platform::toUtf8(footprintFile(t.name)) + ".names";
            std::filesystem::remove(platform::fromUtf8(t.enteredFile), ec);
        }
        auto ran = testrun::run(group.tests, ro);
        // An input that changed during the run may or may not have been seen.
        // With extra arguments (a filter, say) time and result say little about the test.
        if (o.extraArgs.empty()) {
            const auto keysAfter = passKeys(group.tests);
            const std::lock_guard lock(mutex);
            for (std::size_t i = 0; i < ran.size(); ++i) {
                const auto& t = group.tests[i];
                const bool passed = ran[i].status == testrun::Status::Passed, same = group.keys[i].local == keysAfter[i].local;
                if (ro.cancel && *ro.cancel && !passed) continue;  // stopped by us
                history.record(t, ran[i], same ? group.keys[i].local : std::string());
                if (same && passed) shared.store(group.keys[i], ran[i].work);
                if (same && passed && !t.enteredFile.empty()) entered.emplace_back(t.name, group.keys[i].rest);
            }
        }
        const std::lock_guard lock(mutex);
        results.insert(results.end(), std::make_move_iterator(ran.begin()), std::make_move_iterator(ran.end()));
    };
    // Turns the names of the functions that the tests entered into footprints.
    const auto saveFootprints = [&] {
        std::vector<std::string> programs;
        for (const auto& [test, rest] : entered) programs.push_back(test);
        footprints.load(programs);
        platform::forEachRange(entered.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) {
                const auto file = footprintFile(entered[i].first);
                auto namesFile = file;
                namesFile += ".names";
                std::error_code ec;
                std::vector<std::string> functions;
                if (const auto text = platform::readFile(namesFile)) {
                    for (std::string_view rest = *text; !rest.empty();) {
                        const auto end = std::min(rest.find('\n'), rest.size());
                        if (end > 0) functions.emplace_back(rest.substr(0, end));
                        rest.remove_prefix(std::min(end + 1, rest.size()));
                    }
                }
                std::ranges::sort(functions);
                functions.erase(std::ranges::unique(functions).begin(), functions.end());
                std::filesystem::remove(namesFile, ec);
                auto f = footprints.of(entered[i].first, functions);
                f.rest = entered[i].second;
                if (f.state.empty()) std::filesystem::remove(file, ec);
                else if (auto w = f.save(file); !w) diag::debug("{}", w.error().message);
            }
        }, 1);
    };
    const auto saveHistory = [&] {
        if (o.extraArgs.empty())
            if (auto w = history.save(historyFile); !w) diag::debug("{}", w.error().message);
    };

    for (auto& t : tests) history.apply(t);
    if (!o.noBuild) {
        const auto outputsOf = [&](std::span<const testrun::TestCase> of) {
            std::vector<std::string> outputs;
            for (const auto& t : g.targets())
                if (std::ranges::any_of(of, [&](const testrun::TestCase& c) { return c.name == t.name; }))
                    for (auto out : t.outputs) outputs.push_back(g.artifact(out).path);
            return outputs;
        };
        // Tests whose result is waited for, or that the whole run would wait for, are built
        // first and run while the rest is built.
        std::vector<testrun::TestCase> early;
        if (platform.runnable && platform.runner.empty()) {
            const auto which = testrun::earlyTests(tests, jobs);
            for (auto i = which.rbegin(); i != which.rend(); ++i) {
                early.insert(early.begin(), std::move(tests[*i]));
                tests.erase(tests.begin() + static_cast<std::ptrdiff_t>(*i));
            }
        }
        std::atomic<bool> stop = false;
        std::future<void> running;
        if (!early.empty()) {
            if (const int rc = buildOutputs(s, *p, config, o.build, outputsOf(early)); rc != kOk) return rc;
            ro.cancel = &stop;
            running = std::async(std::launch::async, runGroup, select(std::move(early)));
        }
        const int rc = buildOutputs(s, *p, config, o.build, outputsOf(tests));
        if (rc != kOk) {
            stop = true;
            if (running.valid()) running.get();
            saveHistory();
            return rc;
        }
        for (auto& t : tests) history.apply(t);  // whose program changed is known now
        if (running.valid()) {
            // The rest joins them.
            runGroup(select(std::move(tests)));
            running.get();
            tests.clear();
        }
    }
    const auto runner = programRunner(s, platform);
    if (!runner) return kTestsFailed;
    for (auto& t : tests) t.runner = *runner;
    if (!tests.empty()) runGroup(select(std::move(tests)));
    const auto elapsed = start ? std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - *start)
                               : std::chrono::milliseconds(0);
    saveHistory();
    if (!entered.empty()) saveFootprints();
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

}  // namespace windhover::cli
