#include "catch_amalgamated.hpp"

#include <cmakeplus/exec/explain.hpp>

using namespace cmakeplus;

TEST_CASE("explain: ninja reasons are rewritten for people") {
    exec::ExplainReason r;
    REQUIRE(exec::rewriteExplainLine("output out/a.o older than most recent input src/a.h (10 vs 20)", r));
    CHECK(r.path == "out/a.o");
    CHECK(r.because == "is older than its input src/a.h");
    REQUIRE(exec::rewriteExplainLine("output out/b.o doesn't exist", r));
    CHECK(r.path == "out/b.o");
    CHECK(r.because == "does not exist yet");
    REQUIRE(exec::rewriteExplainLine("recorded mtime of out/c.a older than most recent input out/c.o (1 vs 2)", r));
    CHECK(r.path == "out/c.a");
    CHECK(r.because == "was built before its input out/c.o last changed");
    REQUIRE(exec::rewriteExplainLine("command line changed for out/d.o", r));
    CHECK(r.path == "out/d.o");
    CHECK(r.because.starts_with("has a different command line"));
    REQUIRE(exec::rewriteExplainLine("src/gone.h has no in-edge and is missing", r));
    CHECK(r.path == "src/gone.h");
    CHECK_FALSE(exec::rewriteExplainLine("out/a.o is dirty", r));
    REQUIRE(exec::rewriteExplainLine("something new in a later ninja", r));
    CHECK(r.path.empty());
    CHECK(r.because == "something new in a later ninja");
}

TEST_CASE("explain: dry-run output") {
    const auto d = exec::parseDryRun(
        "ninja explain: output out/a.o older than most recent input src/a.h (1 vs 2)\r\n"
        "ninja explain: out/a.o is dirty\n"
        "ninja explain: out/app is dirty\n"
        "[1/2] CXX src/a.cpp\n"
        "[2/2] LINK out/app\n"
        "ninja: build stopped\n");
    REQUIRE(d.reasons.size() == 1);
    CHECK(d.reasons[0].because == "is older than its input src/a.h");
    CHECK(d.dirty == std::vector<std::string>{"out/a.o", "out/app"});
    CHECK(d.steps == std::vector<std::string>{"CXX src/a.cpp", "LINK out/app"});
    CHECK(exec::parseDryRun("ninja: no work to do.\n").steps.empty());
}

TEST_CASE("explain: recorded deps") {
    const auto d = exec::parseDeps(
        "out/a.o: #deps 3, deps mtime 123 (VALID)\n"
        "    src/a.cpp\n"
        "    /usr/include/stdc-predef.h\n"
        "    src/a.h\n"
        "\n"
        "out/b.o: #deps 1, deps mtime 5 (STALE)\n"
        "    src/b.cpp\n"
        "\n");
    REQUIRE(d.size() == 2);
    CHECK(d[0].output == "out/a.o");
    CHECK(d[0].valid);
    CHECK(d[0].inputs == std::vector<std::string>{"src/a.cpp", "/usr/include/stdc-predef.h", "src/a.h"});
    CHECK(d[1].output == "out/b.o");
    CHECK_FALSE(d[1].valid);
    CHECK(exec::parseDeps("    orphan\nnot a record\n").empty());
}

TEST_CASE("check --unity: FAILED blocks of a ninja -k 0 run") {
    const auto f = exec::parseFailures(
        "[1/3] CXX src/a.cpp (unity, 3 files)\n"
        "FAILED: out/x/obj/core/1_unity.o\n"
        "/usr/bin/g++ -c out/x/obj/core/unity/u.cxx -o out/x/obj/core/1_unity.o\n"
        "src/b.cpp:1:12: error: redefinition of 'int helper()'\n"
        "src/a.cpp:2:12: note: previously defined here\n"
        "[2/3] CXX src/d.cpp\n"
        "FAILED: out/with$ space.o out/second.o\n"
        "cl.exe /c x\n"
        "x.cpp(1): error C2065\n"
        "ninja: build stopped: cannot make progress due to previous errors.\n");
    REQUIRE(f.size() == 2);
    CHECK(f[0].outputs == std::vector<std::string>{"out/x/obj/core/1_unity.o"});
    CHECK(f[0].text == "src/b.cpp:1:12: error: redefinition of 'int helper()'\nsrc/a.cpp:2:12: note: previously defined here\n");
    CHECK(f[1].outputs == std::vector<std::string>{"out/with space.o", "out/second.o"});
    CHECK(f[1].text == "x.cpp(1): error C2065\n");
    CHECK(exec::parseFailures("[1/1] CXX a\nninja: no work to do.\n").empty());
}
