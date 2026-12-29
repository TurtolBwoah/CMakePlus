#include "catch_amalgamated.hpp"

#include <windhover/platform/process.hpp>
#include <windhover/testrun/history.hpp>
#include <windhover/testrun/testrun.hpp>

#include <cstdio>
#include <filesystem>

using namespace windhover;
using namespace windhover::testrun;
namespace fs = std::filesystem;

namespace {

// A test case that runs a shell snippet.
TestCase shell(std::string name, std::string script) {
    TestCase c;
    c.name = std::move(name);
#ifdef _WIN32
    c.exe = platform::findOnPath("cmd.exe")->string();
    c.args = {"/d", "/c", script};
#else
    c.exe = "/bin/sh";
    c.args = {"-c", script};
#endif
    c.workingDir = fs::temp_directory_path().string();
    c.timeout = std::chrono::seconds(20);
    return c;
}

// This program again, running the hidden cases below that have `tag`.
TestCase self(std::string tag) {
    TestCase c;
    c.name = "self";
    c.exe = platform::toUtf8(*platform::executablePath());
    c.args = {std::move(tag)};
    c.workingDir = platform::toUtf8(fs::temp_directory_path());
    c.parallelCases = true;
    return c;
}

std::size_t count(std::string_view text, std::string_view what) {
    std::size_t n = 0;
    for (auto at = text.find(what); at != std::string_view::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

}  // namespace

TEST_CASE("split a", "[.split][.fail][.last]") {
    std::puts("ran-a");
    SUCCEED();
}
TEST_CASE("split b", "[.split][.fail]") {
    std::puts("ran-b");
    SUCCEED();
}
TEST_CASE("split c", "[.split][.fail]") {
    std::puts("ran-c");
    SUCCEED();
}
TEST_CASE("split d", "[.fail]") { FAIL("broken-d"); }
TEST_CASE("split skipped", "[.skip]") { SKIP("not here"); }
TEST_CASE("split after skipped", "[.skip]") { std::puts("ran-after"); }

TEST_CASE("a program with parallel cases runs each of them once") {
    RunOptions o;
    o.jobs = 4;
    const auto one = [&](const TestCase& c) { return run(std::vector{c}, o).at(0); };
    const TestResult ok = one(self("[.split]"));
    CHECK(ok.status == Status::Passed);
    for (const char* name : {"ran-a", "ran-b", "ran-c"}) CHECK(count(ok.output, name) == 1);
    CHECK(count(ok.output, "All tests passed") >= 2);  // it was split

    const TestResult bad = one(self("[.fail]"));
    CHECK(bad.status == Status::Failed);
    CHECK(bad.exitCode != 0);
    CHECK(bad.output.starts_with("part "));
    CHECK(count(bad.output, "broken-d") >= 1);

    // The first part has only a skipped case, which Catch2 reports as exit code 4.
    CHECK(one(self("[.skip]")).status == Status::Passed);
    // No case at all is an error, as in an undivided run.
    CHECK(one(self("[.no-such-tag]")).status == Status::Failed);

    // Short tests and tests that write a report stay in one process.
    TestCase quick = self("[.split]");
    quick.lastDuration = std::chrono::milliseconds(50);
    CHECK(count(one(quick).output, "All tests passed") == 1);
    TestCase report = self("[.split]");
    report.args.push_back("--reporter=console::out=-");
    CHECK(count(one(report).output, "All tests passed") == 1);
}

TEST_CASE("run starts urgent tests first, and long ones in time") {
    std::vector<TestCase> tests{shell("short", "exit 0"), shell("urgent", "exit 0"), shell("long", "exit 0")};
    tests[0].lastDuration = std::chrono::milliseconds(20);
    tests[1].lastDuration = std::chrono::milliseconds(10);
    tests[1].urgent = true;
    tests[2].lastDuration = std::chrono::milliseconds(25);
    std::string order;
    RunOptions o;
    o.jobs = 1;
    o.onResult = [&](const TestResult& r, std::size_t, std::size_t) { order += r.name + " "; };
    (void)run(tests, o);
    CHECK(order == "urgent long short ");
    // With two jobs, waiting with a very long one would make the whole run longer.
#ifdef _WIN32
    tests[0].args[2] = tests[1].args[2] = "ping -n 3 127.0.0.1 >nul";
#else
    tests[0].args[1] = tests[1].args[1] = "sleep 1";
#endif
    tests[2].lastDuration = std::chrono::seconds(5);
    o.jobs = 2;
    order.clear();
    (void)run(tests, o);
    CHECK(order.starts_with("long "));
}

TEST_CASE("a pass stands until something the test depends on changes") {
    const fs::path dir = fs::path(WINDHOVER_TEST_TMP) / "pass";
    fs::remove_all(dir);
    REQUIRE(platform::atomicWrite(dir / "data" / "a.txt", "1"));
    TestCase c = self("[.split]");
    c.workingDir = platform::toUtf8(dir);
    const platform::Environment env = platform::currentEnvironment();
    CHECK(passKeys(c, env).local.empty());  // it does not say what it reads
    c.inputs = {platform::toUtf8(dir / "data"), platform::toUtf8(dir / "later.txt")};
    const std::string key = passKeys(c, env).local;
    REQUIRE_FALSE(key.empty());
    CHECK(passKeys(c, env).local == key);

    History h;
    TestResult r{"self", Status::Passed, 0, {}, ""};
    h.record(c, r, key);
    REQUIRE(h.save(dir / "tests.txt"));
    const History loaded = History::load(dir / "tests.txt");
    CHECK(loaded.passStands(c, key));
    CHECK_FALSE(loaded.passStands(c, ""));
    TestCase known = c;
    loaded.apply(known);
    CHECK(known.lastDuration);
    CHECK_FALSE(known.urgent);
    r.status = Status::Failed;
    h.record(c, r, key);
    CHECK_FALSE(h.passStands(c, key));
    h.apply(known);
    CHECK(known.urgent);
    REQUIRE(platform::atomicWrite(dir / "tests.txt", "garbage\n1\t2\n"));
    CHECK_FALSE(History::load(dir / "tests.txt").passStands(c, key));

    TestCase args = c;
    args.args.push_back("-s");
    CHECK(passKeys(args, env).local != key);
    platform::Environment moreEnv = env;
    moreEnv.emplace_back("ZZ_WINDHOVER_TEST", "1");
    CHECK(passKeys(c, moreEnv).local != key);
    REQUIRE(platform::atomicWrite(dir / "data" / "a.txt", "2"));
    CHECK(passKeys(c, env).local != key);
    REQUIRE(platform::atomicWrite(dir / "data" / "a.txt", "1"));
    CHECK(passKeys(c, env).local == key);
    REQUIRE(platform::atomicWrite(dir / "data" / ".sub" / "new.txt", ""));
    CHECK(passKeys(c, env).local != key);
    fs::remove_all(dir / "data" / ".sub");
    CHECK(passKeys(c, env).local == key);
    REQUIRE(platform::atomicWrite(dir / "later.txt", ""));
    CHECK(passKeys(c, env).local != key);
}

TEST_CASE("run reports pass, fail and timeout in input order") {
    std::vector<TestCase> tests{shell("ok", "echo fine"), shell("bad", "echo broken& exit 7"),
                                shell("slow", "echo waiting& ping -n 30 127.0.0.1 >nul")};
#ifndef _WIN32
    tests[1].args[1] = "echo broken; exit 7";
    tests[2].args[1] = "echo waiting; sleep 30";
#endif
    tests[2].timeout = std::chrono::seconds(1);
    std::size_t calls = 0;
    RunOptions o;
    o.jobs = 3;
    o.onResult = [&](const TestResult&, std::size_t done, std::size_t total) {
        ++calls;
        CHECK(done == calls);
        CHECK(total == 3);
    };
    const auto r = run(tests, o);
    REQUIRE(r.size() == 3);
    CHECK(calls == 3);
    CHECK(r[0].name == "ok");
    CHECK(r[0].status == Status::Passed);
    CHECK(r[0].output.starts_with("fine"));
    CHECK(r[1].status == Status::Failed);
    CHECK(r[1].exitCode == 7);
    CHECK(r[2].status == Status::TimedOut);
    CHECK(r[2].output.starts_with("waiting"));
}

TEST_CASE("a missing executable is reported as not run") {
    TestCase c;
    c.name = "ghost";
    c.exe = (fs::temp_directory_path() / "windhover-no-such-test.exe").string();
    c.workingDir = fs::temp_directory_path().string();
    const auto r = run(std::vector{c}, {});
    REQUIRE(r.size() == 1);
    CHECK(r[0].status == Status::NotRun);
    CHECK_FALSE(r[0].output.empty());
}

TEST_CASE("junit report escapes text and counts failures") {
    std::vector<TestResult> rs(3);
    rs[0] = {"a<b", Status::Passed, 0, std::chrono::milliseconds(1500), ""};
    rs[1] = {"c", Status::Failed, 2, std::chrono::milliseconds(10), "got \"x\" & \x01y\n"};
    rs[2] = {"d", Status::TimedOut, -1, std::chrono::milliseconds(10), ""};
    const std::string x = junitXml("suite", rs);
    CHECK(x.find(R"(<testsuites tests="3" failures="2" errors="0")") != std::string::npos);
    CHECK(x.find(R"(name="a&lt;b" time="1.500"/>)") != std::string::npos);
    CHECK(x.find(R"(<failure message="exit code 2"/>)") != std::string::npos);
    CHECK(x.find("got &quot;x&quot; &amp; y") != std::string::npos);
    CHECK(x.find(R"(<failure message="timed out"/>)") != std::string::npos);
}

TEST_CASE("test environment") {
    const platform::Environment base{{"HOME", "/h"}, {"PATH", "/usr/bin:/somewhere"}, {"SystemRoot", "C:\\Windows"}};
    const auto env = testEnvironment(base, "C:/proj/out/debug/bin");
#ifdef _WIN32
    auto it = std::ranges::find_if(env, [](const auto& e) { return e.first == "PATH"; });
    REQUIRE(it != env.end());
    CHECK(it->second.starts_with("C:\\proj\\out\\debug\\bin;C:\\Windows\\System32;"));
    CHECK(it->second.find("somewhere") == std::string::npos);
#else
    CHECK(env == base);
#endif
}
