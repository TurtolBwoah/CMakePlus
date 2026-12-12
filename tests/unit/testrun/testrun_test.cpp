#include "catch_amalgamated.hpp"

#include <cmakeplus/platform/process.hpp>
#include <cmakeplus/testrun/testrun.hpp>

#include <filesystem>

using namespace cmakeplus;
using namespace cmakeplus::testrun;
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

}  // namespace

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
    c.exe = (fs::temp_directory_path() / "cmakeplus-no-such-test.exe").string();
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
