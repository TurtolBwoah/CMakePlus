#!/usr/bin/env python3
"""End-to-end tests for M2 manifest features, on small generated projects.

  when   [[target.X.when]] blocks apply per configuration
  test   `wind test`: build + run, filters, timeouts, JUnit, exit codes
  footprints  tests run again only when a function they entered changed
  shared   test passes in the cache
  early    failed and long tests start before the rest is built
  tune     `wind tune`
  against  `wind report --against <commit>`
  ws     workspaces: members, cross-member deps, running inside a member
  gen    [[generate]] steps: [tools] and host_tool generators, generated
         headers and sources, write-if-changed (restat)
  cache  [cache] runs compiles (and only compiles) through the launcher
  explain  `wind explain` for targets, sources, headers and outputs
  report   the Chrome trace written by each build and `wind report`
  prebuilt  [dependencies.X] prebuilt, a library used without vcpkg
  pch      precompiled headers (pch, pch_reuse_from) and unity builds
  project_pch  precompiled headers picked from the project's own headers
  check    `wind check --unity` finds unity-unsafe code
  pchapply `wind pch <target> --apply` writes a pch.h and sets pch
  warm     `wind warm`, the main branch built ahead of a pull
  helpers  `wind build --with <host>`, compiles on another computer
  shard    `wind build --shard i/n`, one build on several machines
  templates `wind templates <target> --apply` shares repeated instantiations
  start    `wind new`, `wind run`, the short help and typing mistakes
  script   windhover.build scripts: examples/script, options, what makes them run anew
"""
import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import textwrap
import time
import xml.etree.ElementTree as ET

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
MAC = sys.platform == "darwin"


class Failure(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Failure(msg)


def write(root, files):
    for rel, text in files.items():
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(textwrap.dedent(text).lstrip())


def run(wind, root, *args, expect=0, env=None):
    p = subprocess.run([wind, *args], cwd=root, capture_output=True, text=True, encoding="utf-8",
                       errors="replace", env=env)
    out = p.stdout + p.stderr
    if p.returncode != expect:
        raise Failure(f"wind {' '.join(args)} exited {p.returncode}, expected {expect}:\n{out}")
    return out


def program(root, config, name):
    p = subprocess.run([os.path.join(root, "out", config, "bin", name + EXE)], capture_output=True, text=True)
    return p.stdout.strip()


def test_when(wind, work):
    root = os.path.join(work, "when")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "when"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            defines = ['BASE="base"']
            [[target.app.when]]
            cfg = 'config = "release"'
            defines = ['MODE="release"']
            [[target.app.when]]
            cfg = 'debug_assertions'
            defines = ['MODE="debug"']
            [[target.app.when]]
            cfg = 'any(windows, unix)'
            defines = ['HOST="known"']
        """,
        "src/main.cpp": """
            #include <cstdio>
            int main() { std::printf("%s %s %s\\n", BASE, MODE, HOST); }
        """,
    })
    run(wind, root, "build")
    run(wind, root, "build", "--config", "release")
    check(program(root, "debug", "app") == "base debug known", "when: debug defines")
    check(program(root, "release", "app") == "base release known", "when: release defines")
    print("ok: [[when]] blocks apply per configuration")


def test_tests(wind, work):
    root = os.path.join(work, "tests")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "tests"
            [target.core]
            type = "static"
            sources = ["core/*.cpp"]
            public.includes = ["core"]
            [target.unit]
            type = "test"
            sources = ["tests/unit.cpp"]
            deps = ["core"]
            [target.unit.test]
            args = ["expected-arg"]
            working_dir = "tests/data"
            labels = ["fast"]
            [target.failing]
            type = "test"
            sources = ["tests/failing.cpp"]
            [target.failing.test]
            labels = ["fast", "broken"]
            [target.hang]
            type = "test"
            sources = ["tests/hang.cpp"]
            [target.hang.test]
            timeout = 1
            labels = ["slow"]
        """,
        "core/core.cpp": "int answer() { return 42; }\n",
        "core/core.hpp": "int answer();\n",
        "tests/data/input.txt": "data\n",
        "tests/unit.cpp": """
            #include "core.hpp"
            #include <cstdio>
            #include <cstring>
            #include <fstream>
            int main(int argc, char** argv) {
                std::ifstream in("input.txt");
                bool ok = answer() == 42 && in.good() && argc >= 2 && std::strcmp(argv[1], "expected-arg") == 0;
                std::printf("unit: %s argc=%d\\n", ok ? "ok" : "bad", argc);
                return ok ? 0 : 1;
            }
        """,
        "tests/failing.cpp": """
            #include <cstdio>
            int main() { std::puts("assertion failed: 1 == 2"); return 3; }
        """,
        "tests/hang.cpp": """
            #include <chrono>
            #include <thread>
            int main() { std::this_thread::sleep_for(std::chrono::seconds(60)); }
        """,
    })
    out = run(wind, root, "test", "--list")
    out = "\n".join(l for l in out.splitlines() if not l.startswith("capturing the MSVC environment"))
    check(out.split() == ["unit", "[fast]", "failing", "[fast,", "broken]", "hang", "[slow]"], f"test --list:\n{out}")

    out = run(wind, root, "test", "unit")
    check("PASS" in out and "test result: ok. 1 passed" in out, f"test unit:\n{out}")
    check(not os.path.exists(os.path.join(root, "out", "debug", "bin", "failing" + EXE)),
          "test unit built tests that were not selected")

    junit = os.path.join(root, "report.xml")
    out = run(wind, root, "test", "--junit", junit, expect=4)
    check("FAIL" in out and "assertion failed: 1 == 2" in out, f"failure output not shown:\n{out}")
    check("TIMEOUT" in out and "hang" in out, f"timeout not reported:\n{out}")
    check("1 passed, 2 failed (3 total)" in out, f"summary:\n{out}")
    suite = ET.parse(junit).getroot()
    check(suite.get("tests") == "3" and suite.get("failures") == "2", f"junit counts: {suite.attrib}")

    out = run(wind, root, "test", "-l", "fast", "--exclude-label", "broken")
    check("1 passed, 0 failed (1 total)" in out, f"label filter:\n{out}")

    out = run(wind, root, "test", "units", expect=2)
    check("did you mean 'unit'?" in out, f"unknown test:\n{out}")
    out = run(wind, root, "test", "core", expect=2)
    check("'core' is not a test target" in out, f"non-test target:\n{out}")

    # `wind build` builds tests too, and stays a no-op afterwards.
    run(wind, root, "build")
    out = run(wind, root, "build")
    check("no work to do" in out, f"build after test is not a no-op:\n{out}")
    print("ok: wind test")


def test_test_reuse(wind, work):
    """[target.X.test] inputs (a pass stands until something changes) and parallel_cases."""
    root = os.path.join(work, "test-reuse")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "reuse"
            [target.lib]
            type = "shared"
            sources = ["lib.cpp"]
            [target.reads]
            type = "test"
            sources = ["reads.cpp"]
            deps = ["lib"]
            test.inputs = ["data"]
            [target.always]
            type = "test"
            sources = ["always.cpp"]
            [target.cases]
            type = "test"
            sources = ["cases.cpp"]
            test.parallel_cases = true
        """,
        "lib.cpp": """
            #ifdef _WIN32
            __declspec(dllexport)
            #endif
            int limit() { return 1; }
        """,
        "data/value.txt": "1\n",
        "reads.cpp": """
            #include <fstream>
            #ifdef _WIN32
            __declspec(dllimport)
            #endif
            int limit();
            int main() { int v = 9; std::ifstream("data/value.txt") >> v; return v <= limit() ? 0 : 1; }
        """,
        "always.cpp": "int main() { return 0; }\n",
        # Speaks GoogleTest's protocol for splitting a run.
        "cases.cpp": """
            #include <cstdio>
            #include <cstdlib>
            int main() {
                const char* n = std::getenv("GTEST_TOTAL_SHARDS");
                const char* i = std::getenv("GTEST_SHARD_INDEX");
                std::printf("shard %s/%s\\n", i ? i : "-", n ? n : "-");
            }
        """,
    })
    out = run(wind, root, "test", "-v", "-j", "3")
    check("3 passed, 0 failed (3 total)" in out, f"first run:\n{out}")
    check(all(f"shard {i}/3" in out for i in range(3)), f"parallel_cases did not split the run:\n{out}")
    out = run(wind, root, "test")
    check("3 passed (1 unchanged, not run), 0 failed (3 total)" in out, f"second run:\n{out}")
    check("reads" not in out and "always" in out, f"second run:\n{out}")
    junit = os.path.join(root, "report.xml")
    run(wind, root, "test", "--junit", junit)
    check(ET.parse(junit).getroot().get("tests") == "3", "junit leaves out the reused test")
    check("not run" not in run(wind, root, "test", "--rerun"), "--rerun")
    check("not run" not in run(wind, root, "test", "reads"), "a named test must run")

    write(root, {"data/value.txt": "2\n"})
    check("1 failed" in run(wind, root, "test", expect=4), "changed input: the failure must show")
    check("1 failed" in run(wind, root, "test", expect=4), "a failed test must run again")
    write(root, {"data/value.txt": "1\n"})
    check("not run" not in run(wind, root, "test"), "fixed input: must run")
    check("1 unchanged" in run(wind, root, "test"), "fixed input: the new pass stands")
    # Only the shared library changes; the test program itself is not relinked.
    write(root, {"lib.cpp": open(os.path.join(root, "lib.cpp")).read().replace("return 1", "return 0")})
    check("1 failed" in run(wind, root, "test", expect=4), "changed shared library: the failure must show")
    print("ok: test inputs and parallel_cases")


def test_footprints(wind, work):
    """Tests with `inputs` run again only when a function they entered changed."""
    if not sys.platform.startswith("linux") or os.uname().machine != "x86_64":
        print("skip: footprints (x86-64 Linux only)")
        return
    root = os.path.join(work, "footprints")
    lib = """
        #include "lib.h"
        #include <stdexcept>
        static int first(int x) { return x + 1; }
        static int other(int x) { return x + 2; }
        static const int table[] = {5, 6, 7};
        int used(int x) { return first(x); }
        int unused(int x) { return other(x); }
        int entry(int i) { return table[i]; }
        const char* word() { return "word"; }
        int caught() {
            try { throw std::out_of_range("x"); }
            catch (const std::out_of_range&) { return 1; }
            catch (const std::exception&) { return 1; }
        }
        struct Square : Shape { int sides() const override { return 4; } };
        const Shape& square() { static Square s; return s; }
    """
    test = """
        #include "../lib.h"
        #include <string>
        #include <thread>
        #ifdef PARENT
        #include <sys/wait.h>
        #include <unistd.h>
        #endif
        int main() {
            bool ok = true;
            CHECKS
            return ok ? 0 : 1;
        }
    """
    checks = {
        "calls": "std::thread([&] { ok = used(1) == 2; }).join();",
        "reads": "ok = entry(1) == 6;",
        "words": 'ok = std::string(word()) == "word";',
        "catches": "ok = caught() == 1;",
        "shapes": "ok = square().sides() == 4;",
        # In a child process.
        "forks": "if (pid_t p = fork(); p == 0) _exit(used(1) == 2 ? 0 : 1); else { int st = 1; waitpid(p, &st, 0); ok = st == 0; }",
    }
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "footprints"
            cxx_std = "c++20"
            [target.lib]
            type = "static"
            sources = ["lib.cpp", "extra.cpp"]
        """ + "".join(f"""
            [target.{t}]
            type = "test"
            sources = ["tests/{t}.cpp"]
            deps = ["lib"]
            defines = ["PARENT"]
            test.inputs = []
        """ for t in checks),
        "lib.h": """
            #pragma once
            int used(int); int unused(int); int entry(int); const char* word(); int caught();
            struct Shape { virtual ~Shape() = default; virtual int sides() const = 0; };
            const Shape& square();
        """,
        "lib.cpp": lib,
        "extra.cpp": "int extra() { return 0; }\n",
        **{f"tests/{t}.cpp": test.replace("CHECKS", c) for t, c in checks.items()},
    })
    everything = set(checks)

    def ran(expect=0):
        out = run(wind, root, "test", expect=expect)
        return set(re.findall(r"^\[ *\d+/\d+\] (?:PASS|FAIL) +(\w+)", out, re.M)), out

    check(ran()[0] == everything, "first run")
    check(ran()[0] == set(), "second run")

    # GCC and older Clangs put strings and tables of a source in one section, which counts as a whole.
    constants = {"catches", "reads", "words"}

    def edit(old, new, runs, expect=0, file="lib.cpp", also=frozenset()):
        """Changes the library: which tests run (perhaps `also` these), and that the others still pass."""
        path = os.path.join(root, file)
        text = open(path).read()
        check(old in text, f"test bug: {old}")
        write(root, {file: text.replace(old, new)})
        names, out = ran(expect)
        check(runs <= names <= runs | also, f"{old} -> {new}: ran {sorted(names)}, not {sorted(runs)}:\n{out}")
        write(root, {file: text})
        ran()  # back to where everything passes

    edit("return x + 2;", "return x + 3;", set())
    edit("int entry(int i)", "int added(int x) { return x * 9; }\nint entry(int i)", set())
    edit("return x + 1;", "return x + 5;", {"calls", "forks"}, expect=4)
    edit("{5, 6, 7}", "{5, 8, 7}", {"reads"}, expect=4, also=constants)
    edit('"word"', '"sword"', {"words"}, expect=4, also=constants)
    edit("std::out_of_range&) { return 1; }", "std::bad_exception&) { return 2; }", {"catches"})  # still 1, by the other handler
    edit("return 4;", "return 5;", {"shapes"}, expect=4)
    # Same code at the same places, under swapped names.
    edit("static int first(int x) { return x + 1; }\nstatic int other(int x) { return x + 2; }",
         "static int other(int x) { return x + 1; }\nstatic int first(int x) { return x + 2; }", {"calls", "forks"}, expect=4)
    # Runs before main in every program that has it.
    edit("int used(int x) {", "static const int early = [] { return used(3); }();\nint used(int x) {", everything)
    # What a test reads by itself is not in its functions.
    toml = os.path.join(root, "windhover.toml")
    write(root, {"windhover.toml": open(toml).read().replace("test.inputs = []", 'test.args = ["x"]\ntest.inputs = []', 1)})
    check(ran()[0] == {"calls"}, "other arguments")
    check("not run" not in run(wind, root, "test", "--rerun"), "--rerun")
    print("ok: only tests that enter a changed function run again")


def test_shared_passes(wind, work):
    """The cache knows the tests that passed with the same program and inputs."""
    files = {
        "windhover.toml": """
            format = 1
            [project]
            name = "shared"
            [cache]
            backend = "windhover"
            [target.reads]
            type = "test"
            sources = ["reads.cpp"]
            test.inputs = ["data"]
        """,
        "data/value.txt": "1\n",
        "reads.cpp": """
            #include <cstdlib>
            #include <fstream>
            int main() { int v = 9; std::ifstream("data/value.txt") >> v; return std::getenv("SHARED_TEST_FAILS") ? 1 : v - 1; }
        """,
    }
    root = os.path.join(work, "shared-passes")
    if not WINDOWS:
        files["windhover.toml"] = files["windhover.toml"].replace('backend = "windhover"', 'backend = "windhover"\n            portable = true')
    env = dict(os.environ, WINDHOVER_CACHE_DIR=os.path.join(work, "shared-passes-cache"), WINDHOVER_CACHE_VERIFY="0")
    config = ["-c", "release"] if WINDOWS else []  # incremental links of debug builds differ each time
    write(root, files)
    check("[1/1] PASS" in run(wind, root, "test", *config, env=env), "first run")
    says = "passed before with the same program and inputs"
    shutil.rmtree(os.path.join(root, "out"))
    check(says in run(wind, root, "test", *config, env=env), "after a clean")
    check("[1/1] PASS" in run(wind, root, "test", *config, "--rerun", env=env), "--rerun")
    if not WINDOWS:  # MSVC's keys hold the folder
        other = os.path.join(work, "shared-passes-2")
        write(other, files)
        out = run(wind, other, "test", *config, env=dict(env, SOME_VARIABLE="that the test does not name"))
        check(says in out, f"another folder:\n{out}")
        shutil.rmtree(os.path.join(other, "out"))
        check("1 failed" in run(wind, other, "test", *config, env=dict(env, SHARED_TEST_FAILS="1"), expect=4), "a variable that the test reads")
        shutil.rmtree(os.path.join(other, "out"))
        write(other, {"data/value.txt": "2\n"})
        check("1 failed" in run(wind, other, "test", *config, env=env, expect=4), "another input")
    print("ok: test passes in the cache")


def test_early_tests(wind, work):
    """Tests that failed last time are built first and run while the rest is built."""
    root = os.path.join(work, "early-tests")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "early"
            [target.fails]
            type = "test"
            sources = ["fails.cpp"]
            [target.slow]
            type = "test"
            sources = ["slow.cpp"]
            [target.other]
            type = "test"
            sources = ["other.cpp"]
        """,
        "fails.cpp": "int main() { return 1; }\n",
        "slow.cpp": """
            #include <chrono>
            #include <thread>
            int main() { std::this_thread::sleep_for(std::chrono::milliseconds(2500)); }
        """,
        "other.cpp": "int main() { return 0; }\n",
    })
    check("2 passed, 1 failed (3 total)" in run(wind, root, "test", expect=4), "first run")
    write(root, {"fails.cpp": "int main() { return 2; }\n", "other.cpp": "int main() { return 0 * 2; }\n"})
    out = run(wind, root, "test", expect=4)
    check("2 passed, 1 failed (3 total)" in out and out.count("] FAIL") == 1, f"an edit:\n{out}")
    check(out.index("running 2 tests") < out.index("running 1 test\n"), f"the failed and the slow one go first:\n{out}")
    # The rest does not build: the slow test is stopped, and nothing is lost.
    write(root, {"other.cpp": "int main() { return nothing; }\n"})
    start = time.time()
    run(wind, root, "test", expect=1)
    check(time.time() - start < 20, "a build error ends the run")
    write(root, {"other.cpp": "int main() { return 0; }\n", "fails.cpp": "int main() { return 0; }\n"})
    check("3 passed, 0 failed (3 total)" in run(wind, root, "test"), "repaired")
    print("ok: failed and long tests start before the rest is built")


def test_tune(wind, work):
    """`wind tune` measures settings without touching the project's own build."""
    root = os.path.join(work, "tune")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "tune"
            cxx_std = "c++17"
            [defaults]
            std_pch = false  # for now
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
        """,
        "src/main.cpp": "int f0(); int main() { return f0(); }\n",
        **{f"src/f{i}.cpp": f"#include <algorithm>\n#include <functional>\n#include <iostream>\n#include <map>\n#include <regex>\n#include <string>\nint f{i}() {{ return 0; }}\n"
           for i in range(16)},
    })
    run(wind, root, "build")
    commands = open(os.path.join(root, "compile_commands.json")).read()
    before = open(os.path.join(root, "windhover.toml")).read()
    out = run(wind, root, "tune")
    check("std_pch = true" in out and "unity = { enabled = true }" in out, out)
    check(open(os.path.join(root, "windhover.toml")).read() == before, "tune without --apply changed the manifest")
    check(open(os.path.join(root, "compile_commands.json")).read() == commands, "tune changed compile_commands.json")
    check(not os.path.exists(os.path.join(root, "out", "tune")), "tune left its builds behind")
    check("no work to do" in run(wind, root, "build"), "tune touched the project's build")
    out = run(wind, root, "tune", "--apply")
    text = open(os.path.join(root, "windhover.toml")).read()
    # With 16 sources that only read standard headers, one of the two must win by far.
    check("std_pch = true  # for now" in text or "unity = { enabled = true }" in text, f"{out}\n{text}")
    run(wind, root, "build")
    print("ok: tune")


def test_against(wind, work):
    """`report --against` names the header that made compiles slower."""
    if not shutil.which("git"):
        print("skip: report --against (no git)")
        return
    root = os.path.join(work, "against")
    write(root, {
        ".gitignore": "/out/\n/.windhover/\n/compile_commands.json\n",
        "windhover.toml": """
            format = 1
            [project]
            name = "against"
            cxx_std = "c++17"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
        """,
        "src/a.h": "#pragma once\n",
        "src/main.cpp": '#include "a.h"\nint main() { return 0; }\n',
        "src/b.cpp": '#include "a.h"\nint b() { return 0; }\n',
        "src/c.cpp": "int c() { return 0; }\n",
    })

    def git(*args):
        subprocess.run(["git", "-C", root, "-c", "user.name=t", "-c", "user.email=t@example.com", "-c", "commit.gpgsign=false", *args],
                       check=True, capture_output=True)

    git("init", "-q")
    git("config", "core.autocrlf", "true")  # as Git for Windows sets it; it warns
    git("add", "-A")
    git("commit", "-q", "-m", "first")
    check("no compile reads anything" in run(wind, root, "report", "--against", "HEAD"), "nothing changed")
    write(root, {"src/a.h": "#pragma once\n#include <regex>\n"})
    out = run(wind, root, "report", "--against", "HEAD", "--max-slower", "100")
    check("(2 compiles)" in out and re.search(r"\+\d+\.\d+ s +2  src/a\.h \(now includes <regex>\)", out), out)
    check("more than the 0.01 s" in run(wind, root, "report", "--against", "HEAD", "--max-slower", "0.01", expect=1), "over the budget")
    check(not os.path.exists(os.path.join(root, ".windhover", "against")), "report --against left its checkout behind")
    check("cannot compare" in run(wind, root, "report", "--against", "nothing", expect=2), "unknown commit")
    print("ok: report --against")


def test_workspace(wind, work):
    root = os.path.join(work, "ws")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "ws"
            [workspace]
            members = ["libs/*", "app"]
        """,
        "libs/core/windhover.toml": """
            format = 1
            [project]
            name = "core"
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            public.includes = ["include"]
            [target.core_tests]
            type = "test"
            sources = ["tests/*.cpp"]
            deps = ["core"]
        """,
        "libs/core/include/core/core.hpp": "int core_value();\n",
        "libs/core/src/core.cpp": '#include "core/core.hpp"\nint core_value() { return 21; }\n',
        "libs/core/tests/t.cpp": '#include "core/core.hpp"\nint main() { return core_value() == 21 ? 0 : 1; }\n',
        "app/windhover.toml": """
            format = 1
            [project]
            name = "app"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            deps = ["core"]
        """,
        "app/src/main.cpp": '#include <cstdio>\n#include "core/core.hpp"\nint main() { std::printf("%d\\n", core_value() * 2); }\n',
    })
    out = run(wind, root, "build")
    check("CXX libs/core/src/core.cpp" in out and "CXX app/src/main.cpp" in out, f"workspace build:\n{out}")
    check(program(root, "debug", "app") == "42", "workspace: app output")
    check("no work to do" in run(wind, root, "build"), "workspace: second build is not a no-op")

    # Inside a member: build and test that member, with outputs at the workspace root.
    out = run(wind, os.path.join(root, "libs", "core"), "test")
    check("1 passed" in out and "core_tests" in out, f"test inside member:\n{out}")
    check(not os.path.exists(os.path.join(root, "libs", "core", "out")), "member build wrote its own out/")

    # A new member directory is noticed without touching the root manifest.
    write(root, {
        "libs/extra/windhover.toml": """
            format = 1
            [project]
            name = "extra"
            [target.extra]
            type = "static"
            sources = ["src/*.cpp"]
            deps = ["core"]
        """,
        "libs/extra/src/extra.cpp": "int extra() { return 1; }\n",
    })
    out = run(wind, root, "build")
    check("CXX libs/extra/src/extra.cpp" in out, f"new member not built:\n{out}")

    # Duplicate target names across members are an error.
    write(root, {"libs/extra/windhover.toml": """
            format = 1
            [project]
            name = "extra"
            [target.core]
            type = "static"
        """})
    out = run(wind, root, "build", expect=2)
    check("error[E0501]" in out and "libs/core/windhover.toml" in out, f"E0501 missing:\n{out}")
    print("ok: workspaces")


def steps_of(out):
    return [l.split("] ", 1)[1] for l in out.splitlines() if l.startswith("[") and "] " in l]


def test_generate(wind, work):
    root = os.path.join(work, "gen")
    python = sys.executable.replace("\\", "/")
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "gen"
            [tools.python]
            find = ["{os.path.basename(python)}"]
            [target.embed]
            type = "executable"
            host_tool = true
            sources = ["tools/embed.cpp"]
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            [[target.core.generate]]
            name = "version"
            tool = "python"
            args = ["${{in:scripts/gen_version.py}}", "${{in:VERSION}}", "${{out:version.h}}"]
            outputs = ["version.h"]
            public_headers = true
            [[target.core.generate]]
            name = "table"
            tool = "embed"
            args = ["${{out:table.cpp}}", "${{config}}"]
            outputs = ["table.cpp"]
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["core"]
        """,
        "VERSION": "1.0\n",
        "scripts/gen_version.py": """
            import sys
            v = open(sys.argv[1]).read().strip()
            open(sys.argv[2], "w").write('#pragma once\\n#define CORE_VERSION "' + v + '"\\n')
        """,
        "tools/embed.cpp": """
            #include <fstream>
            int main(int, char** argv) {
                std::ofstream(argv[1]) << "const char* table_config() { return \\"" << argv[2] << "\\"; }\\n";
            }
        """,
        "src/core.cpp": '#include "version.h"\nconst char* core_version() { return CORE_VERSION; }\n',
        "app/main.cpp": """
            #include <cstdio>
            #include "version.h"
            const char* table_config();
            int main() { std::printf("%s %s\\n", CORE_VERSION, table_config()); }
        """,
    })
    # The tool is found on PATH: put this Python's directory first.
    env_path = os.path.dirname(python) + os.pathsep + os.environ.get("PATH", "")
    def build():
        p = subprocess.run([wind, "build"], cwd=root, capture_output=True, text=True,
                           env={**os.environ, "PATH": env_path})
        out = p.stdout + p.stderr
        check(p.returncode == 0, f"gen build failed:\n{out}")
        return steps_of(out)

    steps = build()
    check("GEN core/version" in steps and "GEN core/table" in steps, f"generators did not run: {steps}")
    check(any(s.startswith("CXX") and "gen/core/table.cpp" in s for s in steps), f"generated source not compiled: {steps}")
    check(program(root, "debug", "app") == "1.0 debug", "gen: wrong program output")
    check(build() == [], "gen: second build is not a no-op")

    # Rerunning a generator with identical output rebuilds nothing downstream.
    script = os.path.join(root, "scripts", "gen_version.py")
    with open(script, "a", encoding="utf-8") as f:
        f.write("# comment\n")
    steps = build()
    check(steps == ["GEN core/version"], f"unchanged generated header caused rebuilds: {steps}")

    # A changed input regenerates and rebuilds the includers in the same build.
    with open(os.path.join(root, "VERSION"), "w", encoding="utf-8") as f:
        f.write("2.0\n")
    steps = build()
    compiled = sorted(s for s in steps if s.startswith("CXX"))
    check(compiled == ["CXX app/main.cpp", "CXX src/core.cpp"], f"header change rebuilt {compiled}")
    check(program(root, "debug", "app") == "2.0 debug", "gen: output after regeneration")
    print("ok: [[generate]]")


def test_cache(wind, work):
    if WINDOWS:
        print("skip: [cache] (the fake launcher is a shell script)")
        return
    root = os.path.join(work, "cache")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "cache"
            [cache]
            backend = "sccache"
            program = "tools/fake-sccache"
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["core"]
        """,
        "tools/fake-sccache": """
            #!/bin/sh
            echo "$1" >> "$(dirname "$0")/launches.txt"
            exec "$@"
        """,
        "src/core.cpp": "int core() { return 42; }\n",
        "app/main.cpp": """
            #include <cstdio>
            int core();
            int main() { std::printf("%d\\n", core()); }
        """,
    })
    launcher = os.path.join(root, "tools", "fake-sccache")
    os.chmod(launcher, 0o755)
    log = os.path.join(root, "tools", "launches.txt")
    run(wind, root, "build")
    check(program(root, "debug", "app") == "42", "cache: program output")
    with open(log, encoding="utf-8") as f:
        launches = f.read().split()
    check(len(launches) == 2, f"cache: expected 2 launched compiles, got {launches}")
    os.remove(launcher)
    out = run(wind, root, "build", expect=2)
    check("E0801" in out, f"cache: missing launcher should be E0801:\n{out}")
    print("ok: [cache]")


def cached_steps(out):
    """How many steps of two compiles, an archive and a Debug link the own cache
    stores: not incremental links (link.exe), nor thin archives (Linux)."""
    return 4 if WINDOWS and "with lld-link" in out or MAC else 3


def test_own_cache(wind, work):
    """Windhover's own cache (Doc 7): hits after a clean, shadowing headers,
    corrupted blobs, failed compiles, the verifier and `wind cache`."""
    root = os.path.join(work, "own-cache")
    shutil.rmtree(root, ignore_errors=True)
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "owncache"
            [cache]
            backend = "windhover"
            [target.lib]
            type = "static"
            sources = ["lib/*.cpp"]
            public.includes = ["lib/include"]
            [target.app]
            type = "executable"
            sources = ["app/src/*.cpp"]
            deps = ["lib"]
        """,
        "lib/include/lib/lib.h": "#pragma once\nint lib_value();\n#define LIB_EXTRA 0\n",
        "lib/lib.cpp": '#include "lib/lib.h"\nint lib_value() { return 7 + LIB_EXTRA; }\n',
        "app/src/main.cpp": '#include <cstdio>\n#include "lib/lib.h"\n'
                            'int main() { std::printf("value %d extra %d\\n", lib_value(), LIB_EXTRA); }\n',
    })
    cache_dir = os.path.join(work, "own-cache-store")
    shutil.rmtree(cache_dir, ignore_errors=True)
    saved = os.environ.get("WINDHOVER_CACHE_DIR")
    os.environ["WINDHOVER_CACHE_DIR"] = cache_dir
    try:
        def build(expect=0):
            time.sleep(0.15)  # results of files written in the last 100 ms are not stored
            return run(wind, root, "build", expect=expect)

        def rebuild_clean():
            run(wind, root, "clean", "--all")
            return build()

        out = build()
        n = cached_steps(out)
        if f"cache: 0 hits, {n} stored" not in out:
            ninja_file = os.path.join(root, "out", "debug", "build.ninja")
            wrapped = [l for l in open(ninja_file, encoding="utf-8").read().splitlines() if "__cache" in l] \
                if os.path.exists(ninja_file) else ["(no build.ninja)"]
            out += "\nbuild.ninja lines with __cache:\n" + "\n".join(wrapped[:4])
        check(f"cache: 0 hits, {n} stored" in out, f"own cache: first build should store {n} results:\n{out}")
        check(program(root, "debug", "app") == "value 7 extra 0", "own cache: program")
        out = rebuild_clean()
        check(f"cache: {n} hits, 0 stored" in out, f"own cache: a clean rebuild should be all hits:\n{out}")
        check(program(root, "debug", "app") == "value 7 extra 0", "own cache: restored program")
        if n == 4:
            check("[1/" not in out, f"own cache: Ninja ran steps although everything is cached:\n{out}")
            out = build()
            check("no work to do" in out, f"own cache: a build after a restored one should have nothing to do:\n{out}")
        # Split DWARF (Doc 19 P2): restored objects bring their .dwo, and a debugger finds it.
        if os.name != "nt" and not MAC:
            objs = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, "out", "debug", "obj")) for f in fs]
            check(all(os.path.exists(o[:-2] + ".dwo") for o in objs if o.endswith(".o")), f"own cache: .dwo not restored: {objs}")
            if shutil.which("gdb"):
                exe = os.path.join(root, "out", "debug", "bin", "app")
                p = subprocess.run(["gdb", "-batch", "-ex", "info line lib_value", "-ex", "ptype lib_value", exe],
                                   cwd=root, capture_output=True, text=True)
                check("lib.cpp" in p.stdout and "int (void)" in p.stdout, f"gdb on a restored split-DWARF build:\n{p.stdout}{p.stderr}")
        # The report and the trace say which steps came from the cache.
        rep = run(wind, root, "report")
        check(f"cache: {n} steps restored" in rep, f"own cache: report:\n{rep}")
        with open(os.path.join(root, "out", "debug", "trace.json"), encoding="utf-8") as f:
            check(f.read().count('"cache": "restored from the cache"') == n, "own cache: trace lacks cache status")

        # A header that now shadows lib/lib.h for app (quoted includes search
        # the includer's folder first): the cached object must not be used.
        write(root, {"app/src/lib/lib.h": "#pragma once\nint lib_value();\n#define LIB_EXTRA 5\n"})
        out = rebuild_clean()
        check(program(root, "debug", "app") == "value 7 extra 5", f"own cache: shadowing header ignored:\n{out}")
        os.remove(os.path.join(root, "app", "src", "lib", "lib.h"))
        out = rebuild_clean()
        check(program(root, "debug", "app") == "value 7 extra 0", f"own cache: after removing the shadow:\n{out}")
        check(f"cache: {n} hits" in out, f"own cache: the earlier results should be reused:\n{out}")

        # Corrupted blobs are never restored: the build compiles instead.
        # (Small outputs are kept in the results, `ac`.)
        for area in ("ac", "cas"):
            for dirpath, _, files in os.walk(os.path.join(cache_dir, area)):
                for name in files:
                    with open(os.path.join(dirpath, name), "r+b") as f:
                        f.seek(os.path.getsize(f.name) // 2)
                        byte = f.read(1)
                        f.seek(-1, os.SEEK_CUR)
                        f.write(bytes([byte[0] ^ 0xFF]))
        out = rebuild_clean()
        check("cache: 0 hits" in out, f"own cache: corrupted blobs must be misses:\n{out}")
        check(program(root, "debug", "app") == "value 7 extra 0", "own cache: program after corruption")

        # A failing compile stores nothing; fixing it brings back the hit.
        write(root, {"lib/lib.cpp": "int lib_value() { return }\n"})
        out = build(expect=1)
        check("cache:" in out and "stored" in out and "0 stored" in out, f"own cache: failed build:\n{out}")
        write(root, {"lib/lib.cpp": '#include "lib/lib.h"\nint lib_value() { return 7 + LIB_EXTRA; }\n'})
        out = build()
        # GCC keeps the old object when a compile fails, so only the compile runs
        # again; Clang deletes it, so the steps after it run (and hit) too.
        check(re.search(r"cache: [1-3] hit", out) and "0 stored" in out,
              f"own cache: restored source should hit again:\n{out}")

        # The verifier rebuilds every hit and finds no difference.
        os.environ["WINDHOVER_CACHE_VERIFY"] = "1"
        try:
            out = rebuild_clean()
        finally:
            os.environ["WINDHOVER_CACHE_VERIFY"] = "0"
        check("MISMATCH" not in out and f"cache: {n} hits" in out, f"own cache: verifier:\n{out}")

        # __DATE__ and __TIME__ change without any input: never stored.
        write(root, {"lib/lib.cpp": '#include "lib/lib.h"\nint lib_value() { return 7 + (__TIME__[0] == 0); }\n'})
        build()
        out = rebuild_clean()
        check("1 not cacheable" in out, f"own cache: a compile that uses __TIME__ was cached:\n{out}")
        check(program(root, "debug", "app") == "value 7 extra 0", "own cache: program with __TIME__")

        # An input saved while its step runs: the output belongs to the new
        # text and must not be found under the old one.
        write(root, {"in.txt": "old"})
        def step(code):
            time.sleep(0.15)
            return subprocess.run([wind, "__cache", "--key", "ab" * 32, "--direct", "--in", "in.txt", "--out", "out.txt",
                                   "--", sys.executable, "-c", code], cwd=root, capture_output=True, text=True)
        check(step("open('in.txt', 'w').write('new'); open('out.txt', 'w').write('new')").returncode == 0, "own cache: step")
        write(root, {"in.txt": "old"})
        check(step("raise SystemExit(3)").returncode == 3, "own cache: a result made from a newer input was reused")

        stats = run(wind, root, "cache")
        check("results:" in stats and cache_dir.replace("\\", "/") in stats.replace("\\", "/"), stats)
        run(wind, root, "cache", "clear")
        check("results:    0" in run(wind, root, "cache", "stats"), "own cache: clear")
    finally:
        if saved is None:
            os.environ.pop("WINDHOVER_CACHE_DIR", None)
        else:
            os.environ["WINDHOVER_CACHE_DIR"] = saved
    print("ok: own cache")


def test_own_cache_remote(wind, work):
    """[cache] backend = "windhover" with an HTTP remote (Doc 7 §7.10):
    CI uploads, developers download, verify and never upload; a corrupt or
    unreachable remote only costs time."""
    import json
    import urllib.request
    server = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                            "http_cache_server.py"), "--token", "s3cret"],
                              stdout=subprocess.PIPE, text=True)
    port = int(server.stdout.readline())
    base = f"http://127.0.0.1:{port}"

    def stats():
        with urllib.request.urlopen(base + "/admin/stats") as r:
            return json.loads(r.read())

    root = os.path.join(work, "own-cache-remote")
    shutil.rmtree(root, ignore_errors=True)
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "remotecache"
            [cache]
            backend = "windhover"
            remote = "{base}"
            [target.lib]
            type = "static"
            sources = ["lib/*.cpp"]
            public.includes = ["lib/include"]
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["lib"]
        """,
        "lib/include/lib/lib.h": "#pragma once\nint lib_value();\n",
        "lib/lib.cpp": '#include "lib/lib.h"\nint lib_value() { return 42; }\n',
        "app/main.cpp": '#include <cstdio>\n#include "lib/lib.h"\nint main() { std::printf("%d\\n", lib_value()); }\n',
    })
    base_env = {k: v for k, v in os.environ.items() if k not in ("CI", "TF_BUILD", "JENKINS_URL", "WINDHOVER_CACHE_MODE")}

    def build(local, ci=False, token="s3cret", clean=True, expect=0):
        env = dict(base_env, WINDHOVER_CACHE_DIR=os.path.join(work, local), WINDHOVER_CACHE_TOKEN=token)
        if ci:
            env["CI"] = "true"
        if clean:
            subprocess.run([wind, "clean", "--all"], cwd=root, capture_output=True, env=env)
        time.sleep(0.15)
        p = subprocess.run([wind, "build"], cwd=root, capture_output=True, text=True, env=env)
        out = p.stdout + p.stderr
        if p.returncode != expect:
            raise Failure(f"remote cache build exited {p.returncode}:\n{out}")
        return out

    try:
        for d in ("rc-ci", "rc-dev", "rc-dev2", "rc-dev3", "rc-dev4", "rc-dev5"):
            shutil.rmtree(os.path.join(work, d), ignore_errors=True)
        out = build("rc-ci", ci=True)
        n = cached_steps(out)
        check(f"{n} stored ({n} uploaded)" in out, f"remote cache: CI should upload:\n{out}")
        puts = stats()["put"]
        check(puts > 0, "remote cache: nothing was uploaded")

        # A developer with an empty local cache downloads everything.
        out = build("rc-dev")
        check(f"cache: {n} hits ({n} remote), 0 stored" in out,
              f"remote cache: developer should hit the remote:\n{out}")
        check(program(root, "debug", "app") == "42", "remote cache: restored program")
        # ... and then hits locally.
        out = build("rc-dev")
        check(f"cache: {n} hits, 0 stored" in out,
              f"remote cache: second build should hit locally:\n{out}")
        # `wind fetch` does the same without building.
        env5 = dict(base_env, WINDHOVER_CACHE_DIR=os.path.join(work, "rc-dev5"), WINDHOVER_CACHE_TOKEN="s3cret")
        subprocess.run([wind, "clean", "--all"], cwd=root, capture_output=True, env=env5)
        p = subprocess.run([wind, "fetch"], cwd=root, capture_output=True, text=True, env=env5)
        check(p.returncode == 0 and f"{n} out-of-date steps: 0 already cached here, {n} fetched" in p.stdout + p.stderr,
              f"remote cache: fetch:\n{p.stdout}{p.stderr}")
        out = build("rc-dev5", clean=False)
        check(f"cache: {n} hits, 0 stored" in out, f"remote cache: build after fetch:\n{out}")
        # Developers never upload (default mode on a non-CI machine).
        write(root, {"lib/lib.cpp": '#include "lib/lib.h"\nint lib_value() { return 43; }\n'})
        out = build("rc-dev", clean=False)
        check("uploaded" not in out and stats()["put"] == puts, f"remote cache: developer uploaded:\n{out}")
        write(root, {"lib/lib.cpp": '#include "lib/lib.h"\nint lib_value() { return 42; }\n'})

        # A wrong token is an unreachable remote: the build still works.
        out = build("rc-dev2", token="wrong")
        check("remote unreachable" in out and "0 hits" in out, f"remote cache: bad token:\n{out}")
        check(program(root, "debug", "app") == "42", "remote cache: program after a bad token")

        # Corrupted downloads are rejected (SHA-256) and the build compiles instead.
        urllib.request.urlopen(urllib.request.Request(base + "/admin/corrupt", data=b"", method="POST")).read()
        out = build("rc-dev3")
        check("(4 remote)" not in out and "0 hits" in out, f"remote cache: corrupt blobs accepted:\n{out}")
        check(program(root, "debug", "app") == "42", "remote cache: program after corrupt downloads")
    finally:
        server.kill()
        server.wait()
    # The remote is gone: builds go on without it.
    out = build("rc-dev4")
    check("remote unreachable" in out and program(root, "debug", "app") == "42", f"remote cache: server down:\n{out}")
    print("ok: own cache with a remote")


def test_cache_remote(wind, work):
    if WINDOWS:
        print("skip: [cache] remote (the fake launcher is a shell script)")
        return
    root = os.path.join(work, "cache-remote")
    manifest = """
        format = 1
        [project]
        name = "team"
        [cache]
        backend = "sccache"
        program = "tools/sccache"
        remote = "s3://team-bucket/game"
        [target.app]
        type = "executable"
        sources = ["src/*.cpp"]
    """
    write(root, {
        "windhover.toml": manifest,
        # Named sccache so windhover manages the server; records its settings.
        "tools/sccache": """
            #!/bin/sh
            log="$(dirname "$0")/log.txt"
            if [ "$1" = "--stop-server" ]; then echo "stop" >> "$log"; exit 0; fi
            echo "compile bucket=$SCCACHE_BUCKET prefix=$SCCACHE_S3_KEY_PREFIX mode=$SCCACHE_S3_RW_MODE base=$SCCACHE_BASEDIRS" >> "$log"
            exec "$@"
        """,
        "src/main.cpp": "int main() { return 0; }\n",
    })
    os.chmod(os.path.join(root, "tools", "sccache"), 0o755)
    log = os.path.join(root, "tools", "log.txt")

    def lines():
        with open(log, encoding="utf-8") as f:
            return f.read().splitlines()

    env = dict(os.environ)
    for v in ("CI", "TF_BUILD", "JENKINS_URL", "WINDHOVER_CACHE_MODE"):
        env.pop(v, None)

    def build(extra=None):
        e = dict(env, **(extra or {}))
        p = subprocess.run([wind, "build"], cwd=root, capture_output=True, text=True, env=e)
        if p.returncode != 0:
            raise Failure(f"cache-remote build failed:\n{p.stdout}{p.stderr}")

    build()
    got = lines()
    real = os.path.realpath(root)
    check(got == ["stop", f"compile bucket=team-bucket prefix=game mode=READ_ONLY base={real}"]
          or got == ["stop", f"compile bucket=team-bucket prefix=game mode=READ_ONLY base={root}"],
          f"cache-remote: developer build should read only:\n{got}")
    # Same settings: no server restart, nothing to compile.
    build()
    check(len(lines()) == 2, f"cache-remote: no-op build touched the cache:\n{lines()}")
    # On CI the plan changes (read-write), the server restarts, and the
    # next compile writes.
    with open(os.path.join(root, "src", "main.cpp"), "a", encoding="utf-8") as f:
        f.write("int cache_remote_edit();\n")  # a comment would not compile (Doc 19 P3)
    build({"CI": "true"})
    got = lines()
    check(got[2] == "stop" and "mode=READ_WRITE" in got[3], f"cache-remote: CI build should write:\n{got}")
    print("ok: [cache] remote")


def test_doctor(wind, work):
    root = os.path.join(work, "doctor")
    os.makedirs(root)
    out = run(wind, root, "-C", root, "doctor")  # -C: no looking in parent folders
    check("none here" in out and "selected" in out, f"doctor outside a project:\n{out}")
    check(not os.listdir(root), f"doctor outside a project wrote {os.listdir(root)}")


def test_explain(wind, work):
    root = os.path.join(work, "explain")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "explain"
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            public.includes = ["src"]
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["core"]
        """,
        "src/core.h": "int core();\n",
        "src/core.cpp": '#include "core.h"\nint core() { return 7; }\n',
        "app/main.cpp": '#include "core.h"\nint main() { return core() == 7 ? 0 : 1; }\n',
    })
    run(wind, root, "build")
    out = run(wind, root, "explain", "app")
    check("of target app" in out and "up to date" in out, f"explain app after a build:\n{out}")
    out = run(wind, root, "explain", "src/core.cpp")
    check('sources pattern "src/*.cpp" (windhover.toml:6)' in out, f"explain source provenance:\n{out}")
    out = run(wind, root, "explain", "src/core.h")
    check("a header read by 2 compiles" in out, f"explain header:\n{out}")
    # Paths relative to the current directory work too.
    out = run(wind, os.path.join(root, "src"), "explain", "core.cpp")
    check("of target core" in out, f"explain from a subdirectory:\n{out}")

    # Change the header: both objects, the library and the executable would rebuild.
    time.sleep(0.05)
    with open(os.path.join(root, "src", "core.h"), "a", encoding="utf-8") as f:
        f.write("#define CORE_UNUSED_CHANGE 1\n")  # a comment would skip the compiles (Doc 19 P3)
    out = run(wind, root, "explain", "app")
    check("out of date; building it runs 4 steps" in out, f"explain after a header change:\n{out}")
    # (Compiles use restat for early cutoff, so Ninja compares its recorded time.)
    check("is older than its input src/core.h" in out or "was built before its input src/core.h last changed" in out,
          f"explain reason:\n{out}")
    check("CXX src/core.cpp" in out and "CXX app/main.cpp" in out, f"explain steps:\n{out}")
    # explain builds nothing.
    out = run(wind, root, "explain", "app")
    check("out of date" in out, "explain must not build")
    out = run(wind, root, "build", "--explain")
    check("older than most recent input src/core.h" in out, f"build --explain:\n{out}")
    # An unused macro leaves the objects identical: early cutoff skips the
    # archive and the link (Doc 18 L4).
    # Not with MSVC: /Z7 debug info records the header's checksum (as in skeleton A3a).
    if not WINDOWS:
        check("LINK " not in out and "LIB " not in out, f"early cutoff: unused macro relinked:\n{out}")
    # A real change relinks (and leaves a trace with a link for test_report).
    time.sleep(0.05)
    with open(os.path.join(root, "src", "core.cpp"), "w", encoding="utf-8") as f:
        f.write('#include "core.h"\nint core() { volatile int x = 7; return x; }\n')
    out = run(wind, root, "build")
    check("LINK " in out, f"a code change should relink:\n{out}")
    out = run(wind, root, "explain", "nope.cpp", expect=2)
    check("E0010" in out, f"explain unknown path:\n{out}")
    print("ok: explain")


def test_report(wind, work):
    import json
    root = os.path.join(work, "explain")  # reuses the project built by test_explain
    trace_path = os.path.join(root, "out", "debug", "trace.json")
    with open(trace_path, encoding="utf-8") as f:
        trace = json.load(f)
    names = [e["name"] for e in trace["traceEvents"] if e.get("ph") == "X"]
    check("CXX src/core.cpp" in names and any(n.startswith("LINK") for n in names), f"trace events: {names}")
    # A build with nothing to do keeps the last trace.
    before = os.path.getmtime(trace_path)
    run(wind, root, "build")
    check(os.path.getmtime(trace_path) == before, "a no-op build rewrote trace.json")
    out = run(wind, root, "report", "--top", "3")
    for needle in ("Last build:", "Slowest compiles", "Time per target", "Critical path of a full build",
                   "trace.json"):
        check(needle in out, f"report lacks '{needle}':\n{out}")
    run(wind, root, "report", "--top", "x", expect=2)
    out = run(wind, root, "report", "--pch")
    check("No PCH candidates" in out, f"report --pch on a 2-file project:\n{out}")
    # Flame graph SVG: after a build, or from report, at the default or a given path.
    out = run(wind, root, "build", "--flamegraph")
    check("flame graph:" in out and os.path.exists(os.path.join(root, "out", "debug", "build.flamegraph")),
          f"build --flamegraph:\n{out}")
    svg = os.path.join(work, "build-flame.svg")
    run(wind, root, "report", f"--flamegraph={svg}")
    with open(svg, encoding="utf-8") as f:
        check("core.cpp" in f.read(), "the flame graph SVG lacks core.cpp")
    other = os.path.join(work, "flame.svg")
    run(wind, root, "report", f"--flamegraph={other}")
    check(os.path.exists(other), "report --flamegraph=<file> wrote nothing")
    run(wind, root, "build", "--flamegraph=", expect=2)
    print("ok: report")


def test_ide_vs(wind, work):
    import json
    root = os.path.join(work, "explain")  # reuses the project of test_explain
    out = run(wind, root, "ide", "vs")
    for rel in (".vs/tasks.vs.json", ".vs/launch.vs.json", "CppProperties.json"):
        with open(os.path.join(root, rel), encoding="utf-8") as f:
            data = json.load(f)
        check(data, f"ide vs: {rel} is empty")
    with open(os.path.join(root, ".vs", "launch.vs.json"), encoding="utf-8") as f:
        names = [c["name"] for c in json.load(f)["configurations"]]
    check("app (debug)" in names and "app (release)" in names, f"ide vs: launch targets {names}")
    print("ok: ide vs")


def test_pch_unity(wind, work):
    import json
    root = os.path.join(work, "pch")
    files = {
        "windhover.toml": """
            format = 1
            [project]
            name = "pch"
            [configs.fast]
            inherits = "debug"
            unity = { enabled = true, batch = 3 }
            [target.core]
            type = "static"
            sources = ["src/*.cpp", "src/*.c"]
            pch = "src/pch.h"
            unity_exclude = ["src/z_alone.cpp"]
            [target.extra]
            type = "static"
            sources = ["extra/*.cpp"]
            pch_reuse_from = "core"
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["core", "extra"]
        """,
        "extra/extra.cpp": "int extra() { return PCH_SEEN; }\n",
        "src/pch.h": "#pragma once\n#include <string>\n#include <vector>\n#define PCH_SEEN 1\n",
        # helper1 again: only builds because z_alone.cpp is excluded from unity chunks.
        "src/z_alone.cpp": "namespace { int helper1() { return 0; } }\nint alone() { return PCH_SEEN + helper1(); }\n",
        "src/cfile.c": "int cfun(void) { return 2; }\n",
        "app/main.cpp": 'int sum(); int alone(); int extra(); extern "C" int cfun();\n'
                        'int main() { return sum() == 28 && alone() == 1 && cfun() == 2 && extra() == 1 ? 0 : 1; }\n',
    }
    for i in range(1, 8):
        files[f"src/f{i}.cpp"] = (f"namespace {{ int helper{i}() {{ return {i}; }} }}\n"
                                  f"int f{i}() {{ std::vector<int> v{{helper{i}()}}; return v[0]; }}\n")
    files["src/sum.cpp"] = "".join(f"int f{i}();\n" for i in range(1, 8)) + \
        "int sum() { return f1() + f2() + f3() + f4() + f5() + f6() + f7(); }\n"
    write(root, files)

    def steps(out):
        return [l.split("] ", 1)[1] for l in out.splitlines() if l.startswith("[") and "] " in l]

    for config in ("debug", "fast"):
        out = run(wind, root, "build", "-c", config)
        check("PCH src/pch.h" in out, f"{config}: no PCH step:\n{out}")
        check(len([s for s in steps(out) if s.startswith("PCH")]) == 1, f"{config}: extra must reuse core's PCH")
        check("Winvalid-pch" not in out and "not used because" not in out, f"{config}: PCH not used:\n{out}")
        p = subprocess.run([os.path.join(root, "out", config, "bin", "app" + EXE)])
        check(p.returncode == 0, f"{config}: app exited {p.returncode}")

    out = run(wind, root, "build", "-c", "fast")
    check("no work to do" in out, f"fast: second build is not a no-op:\n{out}")
    with open(os.path.join(root, "compile_commands.json"), encoding="utf-8") as f:
        cc = json.load(f)
    names = sorted(os.path.basename(e["file"]) for e in cc)
    check(names == sorted(["cfile.c", "main.cpp", "extra.cpp", "sum.cpp", "z_alone.cpp"] + [f"f{i}.cpp" for i in range(1, 8)]),
          f"compile_commands.json lists unity members, not chunks: {names}")

    # Editing the PCH header rebuilds the PCH and every C++ compile, not the C file.
    time.sleep(0.05)
    with open(os.path.join(root, "src", "pch.h"), "a", encoding="utf-8") as f:
        f.write("#pragma pack()\n")
    s = steps(run(wind, root, "build", "-c", "fast"))
    check("PCH src/pch.h" in s and "CC src/cfile.c" not in s, f"after a pch.h edit: {s}")
    check(any("(unity, " in x for x in s), f"unity chunks did not rebuild: {s}")

    # Adding a source re-chunks locally: most chunks stay as they were.
    with open(os.path.join(root, "src", "f4b.cpp"), "w", encoding="utf-8") as f:
        f.write("int f4b() { return 0; }\n")
    s = steps(run(wind, root, "build", "-c", "fast"))
    compiles = [x for x in s if x.startswith("CXX")]
    check(1 <= len(compiles) <= 3, f"adding one file recompiled {compiles}")

    # Edit isolation (Doc 18 L5): an edited unity member leaves its chunk, so
    # the next edit recompiles only that file.
    isolated_txt = os.path.join(root, "out", "fast", "unity-isolated.txt")
    f2 = os.path.join(root, "src", "f2.cpp")
    time.sleep(0.05)
    with open(f2, "a", encoding="utf-8") as f:
        f.write("int f2_edit_1();\n")
    s = steps(run(wind, root, "build", "-c", "fast"))
    check("CXX src/f2.cpp" in s, f"first edit did not isolate f2.cpp: {s}")
    time.sleep(0.05)
    with open(f2, "a", encoding="utf-8") as f:
        f.write("int f2_edit_2();\n")
    s = steps(run(wind, root, "build", "-c", "fast"))
    compiles = [x for x in s if x.startswith("CXX")]
    check(compiles == ["CXX src/f2.cpp"], f"second edit recompiled {compiles}")
    with open(isolated_txt, encoding="utf-8") as f:
        check(f.read().strip().endswith("/src/f2.cpp"), "unity-isolated.txt lacks f2.cpp")
    p = subprocess.run([os.path.join(root, "out", "fast", "bin", "app" + EXE)])
    check(p.returncode == 0, "fast: app after isolation")

    # With git: once the file matches HEAD it rejoins its chunk at the next plan.
    git = shutil.which("git")
    if git:
        def g(*args):
            subprocess.run([git, "-C", root, "-c", "user.name=t", "-c", "user.email=t@example.com", *args],
                           check=True, capture_output=True)
        g("init", "-q")
        g("add", "-A")
        g("commit", "-q", "-m", "x")
        with open(os.path.join(root, "windhover.toml"), "a", encoding="utf-8") as f:
            f.write("# replan\n")
        s = steps(run(wind, root, "build", "-c", "fast"))
        check("CXX src/f2.cpp" not in s, f"committed f2.cpp did not rejoin its chunk: {s}")
        with open(isolated_txt, encoding="utf-8") as f:
            check(f.read().strip() == "", "unity-isolated.txt not emptied after commit")
    print("ok: pch and unity")


def test_check_unity(wind, work):
    root = os.path.join(work, "check-unity")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "cu"
            [configs.debug]
            unity = { enabled = false, batch = 16 }
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
        """,
        "src/a.cpp": "#include <vector>\nstatic int helper() { return 1; }\nint a() { std::vector<int> v; return helper(); }\n",
        "src/b.cpp": "static int helper() { return 2; }\nint b() { return helper(); }\n",
        "src/c.cpp": "int c() { std::vector<int> v; return 3; }\n",
    })
    out = run(wind, root, "check", "--unity", expect=1)
    check(("redefinition" in out or "already has a body" in out) and "unity_exclude = [\"src/b.cpp\"]" in out, f"check --unity collision:\n{out}")
    check("CXX src/c.cpp on its own" in out, f"check --unity hidden dependency:\n{out}")
    # Fixed code passes.
    write(root, {
        "src/b.cpp": "namespace { int helper_b() { return 2; } }\nint b() { return helper_b(); }\n",
        "src/c.cpp": "#include <vector>\nint c() { std::vector<int> v; return 3; }\n",
    })
    out = run(wind, root, "check", "--unity")
    check("the code is unity-safe" in out, f"check --unity on fixed code:\n{out}")
    run(wind, root, "check", expect=2)
    print("ok: check --unity")


def test_unity_clash(wind, work):
    """Sources that do not work in a unity chunk compile on their own, without an error."""
    root = os.path.join(work, "unity-clash")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "uc"
            [configs.debug]
            unity = { enabled = true, batch = 100 }
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["core"]
        """,
        "app/main.cpp": "int a(); int b();\nint main() { return a() + b() == 3 ? 0 : 1; }\n",
        "src/a.cpp": "static int helper() { return 1; }\nint a() { return helper(); }\n",
        "src/b.cpp": "static int helper() { return 2; }\nint b() { return helper(); }\n",
        "src/c.cpp": "int c() { return 3; }\n",
        "src/d.cpp": "int d() { return 4; }\n",
    })
    unsafe = os.path.join(root, "out", "debug", "unity-unsafe.txt")

    def unsafe_names():
        with open(unsafe, encoding="utf-8") as f:
            return sorted(os.path.basename(x) for x in f.read().split())

    out = run(wind, root, "build")
    check("redefinition" not in out and "already has a body" not in out, f"the clash's errors were shown:\n{out}")
    check('on their own' in out and '"src/b.cpp"' in out, f"no note about b.cpp:\n{out}")
    check(unsafe_names() == ["b.cpp"], f"unsafe: {unsafe_names()}")
    subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)], check=True)
    check("no work to do" in run(wind, root, "build"), "a build after a clash is not up to date")

    # Nothing calls missing(), so only a chunk drags it into the program.
    run(wind, root, "clean")
    write(root, {"src/d.cpp": "int missing();\nint d() { return missing(); }\n"})
    run(wind, root, "build")
    check(unsafe_names() == ["a.cpp", "b.cpp", "c.cpp", "d.cpp"], f"unsafe after a failed link: {unsafe_names()}")
    subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)], check=True)

    # A real error is reported, and the source goes back to its chunk once fixed.
    run(wind, root, "clean")
    write(root, {"src/c.cpp": "int c() { return nonsense; }\n", "src/d.cpp": "int d() { return 4; }\n"})
    out = run(wind, root, "build", expect=1)
    check(out.count("nonsense") >= 1, f"the error is missing:\n{out}")
    check("c.cpp" not in unsafe_names(), f"unsafe after a real error: {unsafe_names()}")
    write(root, {"src/c.cpp": "int c() { return 3; }\n"})
    run(wind, root, "build")
    subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)], check=True)
    # The same for a link.
    write(root, {"app/main.cpp": "int nowhere();\nint main() { return nowhere(); }\n"})
    check("nowhere" in run(wind, root, "build", expect=1), "the link error is missing")
    run(wind, root, "clean")
    check("nowhere" in run(wind, root, "build", expect=1), "the first link's error is missing")
    print("ok: unity clash")


def test_std_pch(wind, work):
    """std_pch = true (Doc 18 L6): the standard headers the sources include are
    precompiled and force-included; `check --std-pch` lists unsafe directives."""
    root = os.path.join(work, "std_pch")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "stdpch"
            [defaults]
            warnings_as_errors = true
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            std_pch = true
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["core"]
        """,
        "src/a.cpp": "#include <vector>\n#include \"local.h\"\nint a() { std::vector<int> v{1, 2}; return v[1]; }\n",
        "src/b.cpp": "#include <string>\n#include <vector>\nint b() { return int(std::string(\"abc\").size()); }\n",
        "src/local.h": "#pragma once\n",
        "app/main.cpp": "int a(); int b();\nint main() { return a() + b() == 5 ? 0 : 1; }\n",
    })
    out = run(wind, root, "build")
    check("PCH std (core)" in out, f"no std PCH step:\n{out}")
    check(out.count("] PCH") == 1, f"app has no std_pch, core has one PCH:\n{out}")
    check("Winvalid-pch" not in out and "not used because" not in out, f"PCH not used:\n{out}")
    found = glob.glob(os.path.join(root, "out", "debug", "pch", "std-*", "windhover_pch.hxx"))
    check(len(found) == 1, f"shared std PCH wrappers: {found}")
    wrapper = found[0]
    with open(wrapper, encoding="utf-8") as f:
        text = f.read()
    check("#include <string>\n" in text and "#include <vector>\n" in text and "local.h" not in text, f"wrapper:\n{text}")
    p = subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)])
    check(p.returncode == 0, f"app exited {p.returncode}")
    check("no work to do" in run(wind, root, "build"), "second build is not a no-op")

    # Without [cache] too, a build from scratch takes the PCH from the last one.
    shutil.rmtree(os.path.join(root, "out"))
    run(wind, root, "build")
    with open(os.path.join(root, "out", "debug", "cache-status.txt"), encoding="utf-8") as f:
        log = f.read()
    check(log.count("\n") == 1 and log.startswith("H "), f"the std PCH was made again:\n{log}")
    check(subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)]).returncode == 0, "app with the kept PCH")
    check("no work to do" in run(wind, root, "build"), "the build after the kept PCH is not a no-op")
    if WINDOWS:  # not with older Clangs elsewhere, see test_project_pch
        time.sleep(0.05)
        with open(os.path.join(root, "src", "local.h"), "a", encoding="utf-8") as f:
            f.write("// a comment\n")
        check("no work to do" in run(wind, root, "build"), "a comment edit compiles something")

    out = run(wind, root, "check", "--std-pch")
    check("safe for all of them" in out, out)

    # A new file (a replan) with another standard header and a define before it.
    time.sleep(0.05)
    write(root, {"src/c.cpp": "#define _USE_MATH_DEFINES\n#include <map>\nint c() { return int(std::map<int, int>{}.size()); }\n"})
    out = run(wind, root, "build")
    check("PCH std (core)" in out, f"the std PCH did not rebuild for <map>:\n{out}")
    with open(wrapper, encoding="utf-8") as f:
        check("#include <map>" in f.read(), "wrapper lacks <map>")
    out = run(wind, root, "check", "--std-pch", expect=1)
    check("core (std_pch on):" in out and "src/c.cpp:1: #define _USE_MATH_DEFINES  (before <map>)" in out, out)

    # Another library with std_pch, other include folders and other defines
    # shares core's PCH: one PCH step for both, the union of headers.
    # A third whose include folder has a file named like a standard header
    # keeps its own.
    write(root, {"lib2/l.cpp": "#include <deque>\n#include <vector>\nint l() { return int(std::deque<int>{1}.size()); }\n",
                 "lib2/inc/l2.h": "#pragma once\n",
                 "lib3/s.cpp": "#include <vector>\nint s() { return int(std::vector<int>{}.size()); }\n",
                 # cl has no #include_next; this path only exists next to MSVC's own headers
                 "lib3/inc/vector": "#include <../include/vector>\n" if os.name == "nt" else "#include_next <vector>\n"})
    with open(os.path.join(root, "windhover.toml"), "a", encoding="utf-8") as f:
        f.write('\n[target.lib2]\ntype = "static"\nsources = ["lib2/*.cpp"]\nincludes = ["lib2/inc"]\n'
                'defines = ["LIB2_BUILD=1"]\nstd_pch = true\n'
                '\n[target.lib3]\ntype = "static"\nsources = ["lib3/*.cpp"]\nincludes = ["lib3/inc"]\nstd_pch = true\n')
    out = run(wind, root, "build")
    check("PCH std (core +1)" in out or "PCH std (lib2 +1)" in out, f"core and lib2 do not share:\n{out}")
    check("PCH std (lib3)" in out and out.count("] PCH") == 2, f"lib3 should keep its own:\n{out}")
    check("Winvalid-pch" not in out and "not used because" not in out, f"PCH not used:\n{out}")
    found = glob.glob(os.path.join(root, "out", "debug", "pch", "std-*", "windhover_pch.hxx"))
    check(len(found) == 1, f"shared std PCH wrappers: {found}")
    with open(found[0], encoding="utf-8") as f:
        text = f.read()
    check("#include <deque>" in text and "#include <map>" in text, f"union of headers:\n{text}")
    check(os.path.isfile(os.path.join(root, "out", "debug", "obj", "lib3", "pch", "windhover_pch.hxx")), "lib3 PCH")

    # std_pch with pch is E0425.
    with open(os.path.join(root, "windhover.toml"), "a", encoding="utf-8") as f:
        f.write('\n[target.other]\ntype = "static"\nsources = ["src/a.cpp"]\nstd_pch = true\npch = "src/local.h"\n')
    out = run(wind, root, "build", expect=2)
    check("E0425" in out, out)


def test_default_std_pch(wind, work):
    """[defaults] std_pch: every target without a PCH of its own, also with the
    standard headers its project headers include, except where a macro must stay
    ahead of them; and nothing for a handful of sources."""
    root = os.path.join(work, "default_std_pch")
    manifest = """
            format = 1
            [project]
            name = "defpch"
            cxx_std = "c++14"
            [defaults]
            std_pch = true
            [target.core]
            type = "static"
            sources = ["core/*.cpp"]
            public.includes = ["inc"]
            [target.off]
            type = "static"
            sources = ["core/a.cpp"]
            includes = ["inc"]
            defines = ["OFF"]
            std_pch = false
            [target.macro]
            type = "static"
            sources = ["macro/*.cpp"]
        """
    files = {f"core/{n}.cpp": f'#include "core.h"\nint {n}() {{ return int(std::vector<int>(2).size()); }}\n' for n in "abcd"}
    write(root, {
        "windhover.toml": manifest,
        "inc/core.h": "#pragma once\n#include <vector>\n#if __cplusplus > 209900L\n#include <no_such_header>\n#include <generator>\n#endif\n",
        "macro/early.h": "#define _USE_MATH_DEFINES\n",
        "macro/m.cpp": '#include "early.h"\n#include <cmath>\ndouble m() { return M_PI; }\n',
        **files,
    })
    out = run(wind, root, "build")
    check(out.count("] PCH") == 1 and "PCH std (core)" in out, f"expected one PCH, for core:\n{out}")
    with open(os.path.join(root, "out", "debug", "build.ninja"), encoding="utf-8") as f:
        users = [line for line in f if "cmd = " in line and "windhover_pch.hxx" in line]
    check(len(users) == 5, f"the PCH step and core's four sources should name the PCH, got {len(users)}")
    shutil.rmtree(root)
    write(root, {"windhover.toml": manifest, "inc/core.h": "#include <vector>\n", "core/a.cpp": files["core/a.cpp"],
                 "macro/m.cpp": "int m;\n"})
    out = run(wind, root, "build")
    check("] PCH" not in out, f"two sources do not pay for a PCH:\n{out}")


def check_gcc_pch_plugin(wind, root):
    """GCC instantiates the templates that a precompiled header uses while it makes
    it: a source that uses none of them does not compile them again."""
    doctor = run(wind, os.path.dirname(root) + "/project_pch", "doctor")
    plugin = re.search(r"pch plugin +(\S+)", doctor)[1]
    version = re.search(r"GCC (\d+\.\d+)", doctor)[1]
    if plugin == "none":  # GCC 14.0 to 14.2 crash with it
        check(version.startswith(("14.0", "14.1", "14.2")), f"the plugin does not work with GCC {version}")
        return
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "gccpchplugin"
            [defaults]
            std_pch = true
            warnings = "high"
            warnings_as_errors = true
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
        """,
        "src/main.cpp": "#include <memory>\n#include <regex>\n#include <string>\n"
                        "struct Base { virtual ~Base() {} int v = 3; };\n"
                        "int main() { auto p = std::make_shared<Base>(); std::string s(\"12\");\n"
                        "    return std::regex_match(s, std::regex(\"[0-9]+\")) ? p->v : 1; }\n",
        **{f"src/s{i}.cpp": f"#include <vector>\nint s{i}() {{ return {i}; }}\n" for i in range(4)},
    })
    out = run(wind, root, "build")
    check("warning" not in out, f"warnings:\n{out}")
    check(subprocess.run([os.path.join(root, "out", "debug", "bin", "app")]).returncode == 3, "app: wrong result")
    # The plugin is a file of .windhover: gone, it is made again.
    os.remove(os.path.join(root, plugin))
    out = run(wind, root, "build")
    check(os.path.exists(os.path.join(root, plugin)) and "] CXX" not in out, f"the plugin is not made again:\n{out}")
    # Another checkout runs the same commands, but for the cache's part, which is the folder's own.
    copy = root + "_copy"
    shutil.copytree(root, copy, ignore=shutil.ignore_patterns("out", ".windhover"))
    run(wind, copy, "build")
    commands = [re.findall(r"^  cmd = (?:.* -- )?(.*c\+\+-header.*)$", open(os.path.join(r, "out", "debug", "build.ninja"), encoding="utf-8").read(), re.M)
                for r in (root, copy)]
    check(commands[0] and "-fplugin=" in commands[0][0] and commands[0] == commands[1], f"commands differ:\n{commands}")


def test_header_edits(wind, work):
    """An edit of a header compiles only what uses the changed part (ADR-011)."""
    root = os.path.join(work, "header_edits")
    n = 8
    header = ["#pragma once", "#include <vector>", "struct Box {", "    int get() const { return value; }", "    int value = 1;", "};"] + \
             [f"inline int one{i}(int x) {{ return x + {i}; }}" for i in range(n)]
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "headeredits"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            pch = "src/all.h"
        """,
        "src/all.h": '#pragma once\n#include "box.h"\n',
        "src/box.h": "\n".join(header) + "\n",
        **{f"src/s{i}.cpp": f'#include "box.h"\nint s{i}() {{ return one{i}(1); }}\n' for i in range(n)},
        "src/main.cpp": "#include <cstdio>\nint s1();\nint s2();\nint main() { std::printf(\"%d %d\", s1(), s2()); }\n",
    })
    out = run(wind, root, "build")
    clang = re.search(r"with Clang (\d+)", out)
    if WINDOWS or MAC or not (clang and int(clang[1]) >= 21 or "with GCC " in out):
        print("skipped: header edits (needs Linux with GCC or Clang 21)")
        return

    def edit(lines, expect=0, env=None):
        time.sleep(0.05)
        with open(os.path.join(root, "src", "box.h"), "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(lines) + "\n")
        out = run(wind, root, "build", expect=expect, env=env)
        return sorted(re.findall(r"\] CXX src/(\w+)\.cpp", out)), out

    done, out = edit(header[:2] + ["// one more line"] + header[2:])
    check(not done, f"a new line in the header compiles {done}:\n{out}")
    header[7] = "inline int one1(int x) { return x + 41; }"
    done, out = edit(header)
    check(done == ["s1"] and program(root, "debug", "app") == "42 3", f"a changed body compiles {done}:\n{out}")
    done, out = edit(header + ["inline int more() { return 1; }"])
    check(not done, f"a new function compiles {done}:\n{out}")
    broken = header + ["inline int more() { return nothing; }"]
    done, out = edit(broken, expect=1)
    check(not done and "nothing" in out, f"a header that does not compile goes on to {done}:\n{out}")
    done, out = edit(header)
    check(not done, f"the header as it was compiles {done}:\n{out}")
    header[4] = "    long value = 1;"
    done, out = edit(header)
    check(not done, f"a class nobody uses compiles {done}:\n{out}")
    header[1] = "#include <list>"
    done, out = edit(header)
    check(len(done) >= n, f"another #include compiles only {done}:\n{out}")

    # The precompiled header is made again after the build that did not need it.
    env = {k: v for k, v in os.environ.items() if k not in ("CI", "WINDHOVER_BACKGROUND")}
    pch = [p for p in glob.glob(os.path.join(root, "out", "debug", "**", "*"), recursive=True) if p.endswith((".gch", ".pch"))]
    old = {p: os.stat(p).st_ino for p in pch}
    done, out = edit(header + ["// the end", "inline int last() { return 1; }"], env=env)
    check(not done, f"a new function compiles {done}:\n{out}")
    deadline = time.time() + 60
    while time.time() < deadline and not any(os.path.exists(p) and os.stat(p).st_ino != i for p, i in old.items()):
        time.sleep(0.05)
    check(any(os.path.exists(p) and os.stat(p).st_ino != i for p, i in old.items()), "the precompiled header is not made again in the background")
    check("no work to do" in run(wind, root, "build"), "the build after that is not a no-op")
    print("ok: header edits compile only what uses the change")


def test_project_pch(wind, work):
    """project_pch = true: headers of the project that many sources include are
    precompiled, and nothing a source sees changes."""
    root = os.path.join(work, "project_pch")

    def big(name, extra=""):
        lines = "".join(f"inline int {name}{i}() {{ return {i}; }}\n" for i in range(14000))
        return f"#pragma once\n#include <vector>\n{lines}{extra}\n"

    n = 12
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "projectpch"
            [defaults]
            std_pch = true
            project_pch = true
            warnings_as_errors = true
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
        """,
        "src/config.h": "#pragma once\n",
        **{f"src/s{i}.cpp": f"#include \"big.h\"\nint s{i}() {{ return big{i}(); }}\n" for i in range(n)},
        "src/main.cpp": "#include \"config.h\"\n#include \"big.h\"\n#include <cstdio>\nint s1();\n"
                        "int main() { std::printf(\"%d %d\", s1(), mode()); }\n",
    })
    write(root, {"src/big.h": big("big", "#ifdef MODE\ninline int mode() { return MODE; }\n#else\n"
                                         "inline int mode() { return 0; }\n#endif")})
    out = first = run(wind, root, "build")
    check(out.count("] PCH src/big.h") == 1, f"big.h is not precompiled once:\n{out}")
    check("Winvalid-pch" not in out and "not used because" not in out, f"PCH not used:\n{out}")
    check(program(root, "debug", "app") == "1 0", "wrong output")
    check("no work to do" in run(wind, root, "build"), "second build is not a no-op")

    # A comment in the precompiled header compiles nothing. The next source to
    # compile still gets one that the compiler accepts.
    def append(rel, text):
        time.sleep(0.05)
        with open(os.path.join(root, rel), "a", encoding="utf-8", newline="\n") as f:
            f.write(text)
    # Not with Clang before 21 on Linux, which cannot leave out the checksums in debug info.
    clang = re.search(r"with Clang (\d+)", out)
    if WINDOWS or not (clang and int(clang[1]) < 21):
        append("src/big.h", "// a comment\n")
        check("no work to do" in run(wind, root, "build"), "a comment edit in big.h compiles something")
        append("src/s2.cpp", "int more() { return 1; }\n")
        out = run(wind, root, "build")
        check("CXX src/s2.cpp" in out and "s3.cpp" not in out and "] PCH" not in out, f"not only s2.cpp compiled:\n{out}")
        if "with MSVC" in first:  # s2.cpp got it from the precompiled header, the others from Windhover
            with open(os.path.join(root, "src", "big.h"), "rb") as f:
                now = hashlib.sha256(f.read()).digest()
            objs = [o for o in glob.glob(os.path.join(root, "out", "debug", "obj", "**", "*.obj"), recursive=True) if re.search(r"s\d+(\.cpp)?\.obj$", o)]
            old = [o for o in objs if now not in open(o, "rb").read()]
            check(len(objs) == n and not old, f"objects without the new checksum of big.h: {old} of {objs}")
        check("no work to do" in run(wind, root, "build"), "the build after a comment edit is not a no-op")
        run(wind, root, "build")

    # A macro that big.h reads, defined before it in one source: that source
    # may not use the precompiled header any more.
    append("src/config.h", "#define MODE 7\n")
    out = run(wind, root, "build")
    check(program(root, "debug", "app") == "1 7", f"main.cpp does not see MODE in big.h:\n{out}")
    check("s3.cpp" not in out, f"sources without config.h compiled again:\n{out}")
    append("src/big.h", "inline int late() { return 1; }\n[[maybe_unused]] static const int atStart = late();\n")
    out = run(wind, root, "build")
    check(f"s{n - 1}.cpp" in out and "main.cpp" in out, f"an edit in big.h must reach every user:\n{out}")

    # A header that only compiles after a system header its users include first:
    # the build goes on without the precompiled header, now and next time.
    os.remove(os.path.join(root, "src", "config.h"))
    for i in range(n):
        write(root, {f"src/s{i}.cpp": f"#include <signal.h>\n#include \"needs.h\"\nint s{i}() {{ return needs{i}(); }}\n"})
    write(root, {"src/needs.h": big("needs", "inline int sig(int) { return SIGINT + int(sizeof(sig_atomic_t)); }"),
                 "src/main.cpp": "int s1();\nint main() { return s1() - 1; }\n"})
    os.remove(os.path.join(root, "src", "big.h"))
    run(wind, root, "clean")
    out = run(wind, root, "build")
    check("error:" not in out, f"the failed precompiled header is reported:\n{out}")
    check(subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)]).returncode == 0, "app failed")
    check("no work to do" in run(wind, root, "build"), "the build after the fallback is not a no-op")
    # An error of the source's own is reported.
    append("src/s4.cpp", "int broken() { return missing; }\n")
    out = run(wind, root, "build", expect=1)
    check("missing" in out, f"no error for s4.cpp:\n{out}")

    # Targets whose defines change nothing in the header share one. GCC would refuse it, since the
    # header names EXPORTING in lines that it skips.
    root = os.path.join(work, "project_pch_defines")
    # MSVC's /D takes no macros with arguments.
    value, twice = ("VALUE=2", "VALUE * 2") if WINDOWS else ("VALUE(x)=(x)*2", "VALUE(2)")
    use = f"#ifndef EXPORTING\n#error EXPORTING is not defined\n#endif\nstatic_assert(EXPORTING == 3 && {twice} == 4);\n"
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "projectpchdefines"
            [defaults]
            std_pch = true
            project_pch = true
            [target.lib]
            type = "static"
            sources = ["lib/*.cpp"]
            defines = ["EXPORTING=3", "{value}"]
            includes = ["."]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            includes = ["."]
            deps = ["lib"]
        """,
        "big.h": big("big", "#ifdef _WIN32\n#ifdef EXPORTING\n#define API 1\n#endif\n#endif"),
        **{f"lib/l{i}.cpp": f"#include \"big.h\"\n{use}int l{i}() {{ return big{i}(); }}\n" for i in range(6)},
        **{f"src/s{i}.cpp": f"#include \"big.h\"\n#ifdef EXPORTING\n#error\n#endif\nint s{i}() {{ return big{i}(); }}\n" for i in range(6)},
        "src/main.cpp": "#include \"big.h\"\nint l1();\nint main() { return l1() - 1; }\n",
    })
    out = run(wind, root, "build")
    check("not used because" not in out and "warning" not in out, f"PCH not used by both targets:\n{out}")
    if not WINDOWS:
        check(out.count("] PCH big.h") == 1, f"big.h is not precompiled once:\n{out}")
    check("no work to do" in run(wind, root, "build"), "the build with defines after the PCH is not a no-op")
    write(root, {"windhover.toml": open(os.path.join(root, "windhover.toml"), encoding="utf-8").read().replace("EXPORTING=3", "EXPORTING=4")})
    out = run(wind, root, "build", expect=1)
    check("static assertion failed" in out or "static_assert" in out or "C2338" in out, f"the changed define does not reach the sources:\n{out}")

    if re.search(r"with GCC ", first):
        check_gcc_pch_plugin(wind, os.path.join(work, "gcc_pch_plugin"))

    # Clang: one precompiled header adds to another. A comment edit remakes
    # both, in order, and when the lower one fails its users of any level go without.
    if clang:
        root = os.path.join(work, "project_pch_chain")
        write(root, {
            "windhover.toml": """
                format = 1
                [project]
                name = "projectpchchain"
                [defaults]
                std_pch = true
                project_pch = true
                [target.app]
                type = "executable"
                sources = ["src/*.cpp"]
            """,
            "src/low.h": big("low"),
            "src/high.h": big("high"),
            **{f"src/s{i}.cpp": "#include <fenv.h>\n#include \"low.h\"\n" + ("#include \"high.h\"\n" if i < 6 else "") +
                                f"int s{i}() {{ return low{i}(); }}\n" for i in range(n)},
            "src/main.cpp": "int s1();\nint main() { return s1() - 1; }\n",
        })
        out = run(wind, root, "build")
        check(out.count("] PCH") == 3, f"not one precompiled header each for std, low.h and high.h:\n{out}")
        if WINDOWS or int(clang[1]) >= 21:
            append("src/low.h", "// a comment\n")
            append("src/s2.cpp", "int more() { return 1; }\n")
            out = run(wind, root, "build")
            check("CXX src/s2.cpp" in out and "s3.cpp" not in out and "] PCH" not in out, f"not only s2.cpp compiled:\n{out}")
            check("no work to do" in run(wind, root, "build"), "the build after a comment edit is not a no-op")
        run(wind, root, "clean")
        append("src/low.h", "inline int env(int) { return FE_TONEAREST + int(sizeof(fenv_t)); }\n")
        out = run(wind, root, "build")
        check("error:" not in out, f"the failed precompiled header is reported:\n{out}")
        unsafe = open(os.path.join(root, "out", "debug", "pch-unsafe.txt"), encoding="utf-8").read()
        check("s1.cpp" in unsafe and "s11.cpp" in unsafe, f"not all users go without:\n{unsafe}")
        check(subprocess.run([os.path.join(root, "out", "debug", "bin", "app")]).returncode == 0, "app failed")
        check("no work to do" in run(wind, root, "build"), "the build after the fallback is not a no-op")
    print("ok: project_pch")


def has_windhover_clang():
    base = os.environ.get("LOCALAPPDATA") if os.name == "nt" else \
        os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    return os.path.isdir(os.path.join(base or "", "windhover", "clang"))


def import_std_toolchains():
    """(prefer, compile_options) of the compilers here that have a std module."""
    if os.name == "nt":
        yield "msvc", []
        if shutil.which("clang-cl"):
            yield "clang-cl", []
        if has_windhover_clang():
            yield "windhover-clang", []
        return
    for family, exe, flags, name in (("clang", "clang++", ["-stdlib=libc++"], "libc++.modules.json"),
                                     ("clang", "clang++", [], "libstdc++.modules.json"),
                                     ("gcc", os.environ.get("CXX", "g++"), [], "libstdc++.modules.json")):
        exe = shutil.which(exe)
        if not exe or (family == "gcc") == ("clang" in os.path.basename(exe)):
            continue
        p = subprocess.run([exe, *flags, "-print-file-name=" + name], capture_output=True, text=True)
        if p.returncode == 0 and os.path.isabs(p.stdout.strip()) and os.path.exists(p.stdout.strip()):
            yield family, flags


def test_import_std(wind, work):
    """import_std = true (Doc 18 L7): the std module is built once per flag set
    and `import std;` works, with every compiler here that has the module."""
    found = list(import_std_toolchains())
    if not found:
        print("import_std: skipped (no std module: needs GCC 15, libc++ 17 or MSVC)")
    for i, (toolchain, flags) in enumerate(found):
        print(f"import_std: {toolchain} {flags}")
        try:
            check_import_std(wind, os.path.join(work, f"import_std{i}"), toolchain, flags)
        except Failure as e:
            if "is too old for it" not in str(e):
                raise
            print("import_std: skipped, the compiler is too old")


def check_import_std(wind, root, toolchain, options):
    toolchain, flags = json.dumps([toolchain]), json.dumps(options)
    link = flags
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "importstd"
            cxx_std = "c++23"
            [toolchain]
            prefer = {toolchain}
            [defaults]
            warnings = "high"
            warnings_as_errors = true
            [target.util]
            type = "static"
            sources = ["lib/*.cpp"]
            import_std = true
            compile_options = {flags}
            [target.util2]
            type = "static"
            sources = ["lib2/*.cpp"]
            import_std = true
            compile_options = {flags}
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            deps = ["util", "util2"]
            import_std = true
            compile_options = {flags}
            link_options = {link}
        """,
        "lib/u.cpp": 'import std;\nstd::string greet(int n) { return std::format("hi {}", n); }\n',
        "lib2/v.cpp": "import std;\nint biggest(const std::vector<int>& v) { return std::ranges::max(v); }\n",
        "src/main.cpp": "import std;\nstd::string greet(int);\nint biggest(const std::vector<int>&);\n"
                        "int main() { std::vector<int> v{1, 5, 3}; std::println(\"{} {}\", greet(int(v.size())), biggest(v)); }\n",
    })
    # [toolchain] prefer decides
    drop = {"WINDHOVER_TOOLCHAIN"} if "gcc" in toolchain else {"WINDHOVER_TOOLCHAIN", "CXX", "CC"}
    env = {k: v for k, v in os.environ.items() if k not in drop}
    out = run(wind, root, "build", env=env)
    std_steps = [l for l in out.splitlines() if "] STD module" in l]
    # util and util2 share one module; app has its own only if its flags differ (-fPIC on Linux).
    check(1 <= len(std_steps) <= 2, f"expected the std module once per flag set:\n{out}")
    check(program(root, "debug", "app") == "hi 3 5", f"app printed {program(root, 'debug', 'app')!r}")
    check("no work to do" in run(wind, root, "build", env=env), "second build is not a no-op")
    time.sleep(0.05)
    write(root, {"lib2/v.cpp": "import std;\nint biggest(const std::vector<int>& v) { return std::ranges::max(v) + 1; }\n"})
    out = run(wind, root, "build", env=env)
    check("STD module" not in out and "CXX lib2/v.cpp" in out, f"an edit rebuilt the std module:\n{out}")
    got = program(root, "debug", "app")
    check(got == "hi 3 6", f"after the edit the app printed {got!r}; the build said:\n{out}")


def test_modules(wind, work):
    """C++20 modules of the project itself: partitions, implementation units and
    imports across targets, with edges that follow the sources."""
    names = ["msvc", "clang-cl"] if os.name == "nt" else ["clang", "gcc"]
    found = [n for n in names if n == "msvc" or shutil.which({"clang": "clang++"}.get(n, n))]
    if has_windhover_clang():
        found.append("windhover-clang")
    if "gcc" in found:
        out = subprocess.run([os.environ.get("CXX", "g++"), "--version"], capture_output=True, text=True).stdout
        version = re.search(r"\) (\d+)\.", out)
        if "clang" in out or not version or int(version.group(1)) < 14:
            found.remove("gcc")
    if MAC and "clang" in found:
        found.remove("clang")
        root = os.path.join(work, "modules_xcode")
        write(root, {"windhover.toml": """
            format = 1
            [project]
            name = "modules"
            cxx_std = "c++20"
            [target.app]
            type = "executable"
            sources = ["*.cppm", "*.cpp"]
        """, "m.cppm": "export module m;\n", "main.cpp": "int main() {}\n"})
        check("E0428" in run(wind, root, "build", expect=2), "modules: Xcode's Clang has none, and nothing says so")
    for toolchain in found:
        print(f"modules: {toolchain}")
        check_modules(wind, os.path.join(work, "modules_" + toolchain), toolchain)


def check_modules(wind, root, toolchain):
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "modules"
            cxx_std = "c++20"
            [toolchain]
            prefer = ["{toolchain}"]
            [defaults]
            warnings = "high"
            warnings_as_errors = true
            std_pch = true
            [configs.debug]
            [configs.release]
            unity = {{ enabled = true }}
            [target.math]
            type = "static"
            sources = ["math/*.cppm", "math/*.cpp"]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            deps = ["math"]
        """,
        "math/math.cppm": "module;\n#include <string>\nexport module math;\nexport import :types;\n"
                          "export int area(Size s);\nexport std::string text(Size s);\nexport inline int twice(int x) { return 2 * x; }\n",
        "math/types.cppm": "export module math:types;\nexport struct Size { int w, h; };\n",
        "math/table.cppm": "module math:table;\nint factor() { return 1; }\n",
        "math/area.cpp": "module;\n#include <string>\nmodule math;\nimport :table;\n"
                         "int area(Size s) { return s.w * s.h * factor(); }\nstd::string text(Size s) { return std::to_string(area(s)); }\n",
        "math/plain.cpp": "#include <vector>\nint plain() { return int(std::vector<int>(3).size()); }\n",
        "src/main.cpp": "#include <cstdio>\n#include <string>\nimport math;\nint plain();\n"
                        "int main() { std::printf(\"%s %d %d\\n\", text(Size{2, 3}).c_str(), twice(4), plain()); }\n",
    })
    drop = {"WINDHOVER_TOOLCHAIN"} if toolchain == "gcc" else {"WINDHOVER_TOOLCHAIN", "CXX", "CC"}
    env = {k: v for k, v in os.environ.items() if k not in drop}

    def build(*args, expect=0):
        time.sleep(0.05)
        return run(wind, root, "build", *args, expect=expect, env=env)

    def app(config="debug"):
        return program(root, config, "app")

    build()
    check(app() == "6 8 3", f"app printed {app()!r}")
    check("no work to do" in build(), "second build is not a no-op")
    build("--config", "release")  # unity: module units stay on their own
    check(app("release") == "6 8 3", f"release app printed {app('release')!r}")

    # Only what imports a unit follows it.
    write(root, {"math/table.cppm": "module math:table;\nint factor() { return 10; }\n"})
    out = build()
    check(app() == "60 8 3", f"after an edit in a partition: {app()!r}")
    check("main.cpp" not in out and "math.cppm" not in out, f"units that don't import :table were compiled:\n{out}")

    # A comment in an interface.
    with open(os.path.join(root, "math", "math.cppm"), "a", newline="\n") as f:
        f.write("// a comment\n")
    out = build()
    if toolchain in ("msvc", "clang-cl"):  # importers hold the interface's checksum in their debug info
        with open(os.path.join(root, "math", "math.cppm"), "rb") as f:
            now = hashlib.sha256(f.read()).digest()
        objects = [os.path.join(d, n) for d, _, names in os.walk(os.path.join(root, "out", "debug", "obj", "app")) for n in names if n.endswith(".obj")]
        if toolchain == "msvc":
            check(not steps_of(out), f"a comment in an interface compiled something:\n{out}")
        check(any(now in open(o, "rb").read() for o in objects) or ("clang-cl" in out and not steps_of(out)), f"the importer has an old checksum of math.cppm:\n{out}")
    elif toolchain != "clang":  # Clang before 21 writes checksums that force a compile
        check(not steps_of(out), f"a comment in an interface compiled something:\n{out}")

    # A new function above what the importers use (ADR-011).
    if sys.platform.startswith("linux") and toolchain != "clang":
        text = open(os.path.join(root, "math", "math.cppm")).read()
        write(root, {"math/math.cppm": text.replace("export int area", "export int leftover(int x) {\n    return x;\n}\nexport int area")})
        out = build()
        check(re.findall(r"\] CXX (\S+)", out) == ["math/math.cppm"] and app() == "60 8 3", f"a new function in an interface compiled:\n{out}")
        write(root, {"math/math.cppm": text.replace("2 * x", "3 * x")})
        out = build()
        check(app() == "60 12 3" and "area.cpp" not in out, f"a changed inline function in an interface ({app()!r}):\n{out}")
        write(root, {"math/math.cppm": text})
        build()

    # A new module and a new import, then both gone again.
    main = open(os.path.join(root, "src", "main.cpp")).read()
    write(root, {"math/extra.cppm": "export module extra;\nexport inline int extra() { return 5; }\n",
                 "src/main.cpp": main.replace("import math;", "import math;\nimport extra;").replace("plain())", "plain() + extra())")})
    build()
    check(app() == "60 8 8", f"with a new module: {app()!r}")
    write(root, {"math/extra.cppm": "export module extra;\nexport inline int extra() { return 6; }\n"})
    build()
    check(app() == "60 8 9", f"after an edit in the new module: {app()!r}")
    os.remove(os.path.join(root, "math", "extra.cppm"))
    build(expect=1)  # main.cpp still imports it
    write(root, {"src/main.cpp": main})
    build()
    check(app() == "60 8 3", f"without the new module: {app()!r}")

    # Mistakes are reported before anything is compiled.
    write(root, {"math/again.cppm": "export module math;\n"})
    out = build(expect=2)
    check("E0427" in out and "again.cppm" in out and "math.cppm" in out, f"two units of one name:\n{out}")
    write(root, {"math/again.cppm": "export module again;\nimport again2;\n", "math/again2.cppm": "export module again2;\nimport again;\n"})
    out = build(expect=2)
    check("again.cppm" in out and "cycle" in out, f"modules that import each other:\n{out}")


def test_shared_msvc(wind, work):
    """The captured MSVC environment is shared between projects (Doc 8 §8.1)."""
    if os.name != "nt":
        print("shared MSVC environment: skipped (Windows only)")
        return
    local, temp = os.path.join(work, "shared_msvc_user"), os.path.join(work, "shared_msvc_temp")
    os.makedirs(local)
    os.makedirs(temp)
    # Not a developer prompt: its environment is never shared.
    env = {k: v for k, v in os.environ.items() if k.lower() not in ("vctoolsinstalldir", "include", "lib")}
    env.update(LOCALAPPDATA=local, WINDHOVER_TOOLCHAIN="msvc")

    def build(name, **extra):
        root = os.path.join(work, "shared_msvc_" + name)
        write(root, {
            "windhover.toml": """
                format = 1
                [project]
                name = "shared"
                [target.app]
                type = "executable"
                sources = ["main.cpp"]
            """,
            "main.cpp": '#include <cstdio>\nint main() { std::puts("hi"); }\n',
        })
        start = time.time()
        out = run(wind, root, "build", env={**env, **extra})
        check(program(root, "debug", "app") == "hi", out)
        return "capturing the MSVC environment" in out, time.time() - start

    captured, first = build("a")
    check(captured, "the first project captures the environment")
    captured, second = build("b", TEMP=temp, TMP=temp)
    check(not captured, "the second project reuses it")
    with open(os.path.join(work, "shared_msvc_b", ".windhover", "toolchains", "msvc.txt"), encoding="utf-8") as f:
        check("shared_msvc_temp" in f.read(), "the second project uses its own temp folder")
    shared = os.path.join(local, "windhover", "toolchains", "msvc.txt")
    with open(shared, encoding="utf-8") as f:
        text = f.read()
    for name, damaged in (("cut", text[:len(text) // 2]),
                          ("old", re.sub(r"(?m)^(stamp\t.*\t)\d+$", r"\g<1>1", text, count=1))):
        check(damaged != text, name)
        with open(shared, "w", encoding="utf-8", newline="\n") as f:
            f.write(damaged)
        check(build(name)[0], f"a shared record that is {name} is not used")
    print(f"ok: shared MSVC environment (first project {first:.1f} s, next {second:.1f} s)")


def test_shared_toolchain(wind, work):
    """What the probes found out about GCC or Clang is shared between projects
    (Doc 8 §8.1), until one of the files changes or a linker is added."""
    real = shutil.which(os.environ.get("CXX", "g++"))
    if WINDOWS or not real:
        print("shared toolchain cache: skipped (needs GCC or Clang)")
        return
    clang = MAC or "clang" in os.path.basename(real)
    bindir = os.path.join(work, "shared_tc_bin")
    os.makedirs(bindir)
    cxx = os.path.join(bindir, "clang++" if clang else "g++")
    log = os.path.join(work, "shared_tc_log")

    def compiler(note=""):
        with open(cxx, "w", encoding="utf-8") as f:
            f.write(f'#!/bin/sh\n# {note}\necho "$@" >> {log}\nexec {real} "$@"\n')
        os.chmod(cxx, 0o755)

    compiler()
    env = dict(os.environ, CXX=cxx, WINDHOVER_TOOLCHAIN="clang" if clang else "gcc", XDG_CACHE_HOME=os.path.join(work, "shared_tc_cache"),
               PATH=bindir + os.pathsep + os.environ["PATH"])

    def probes(name):
        root = os.path.join(work, "shared_tc_" + name)
        write(root, {
            "windhover.toml": """
                format = 1
                [project]
                name = "shared"
                [target.app]
                type = "executable"
                sources = ["main.cpp"]
            """,
            "main.cpp": "int main() {}\n",
        })
        open(log, "w").close()
        run(wind, root, "graph", env=env)
        with open(log, encoding="utf-8") as f:
            return len(f.readlines())

    def plugin(name):
        d = os.path.join(work, "shared_tc_" + name, ".windhover", "toolchains")
        return [f for f in os.listdir(d) if f.endswith(".so")]

    check(probes("a") > 0, "the first project probes the compiler")
    if not clang and not plugin("a"):
        print("shared toolchain cache: skipped (GCC's plugin for precompiled headers does not work)")
        return
    # GCC only tries its plugin for precompiled headers in the new place.
    again = 0 if clang else 1
    check(probes("b") == again, "the second project does not")
    check(plugin("a") == plugin("b"), "the second project has the plugin too")
    compiler("another version")
    check(probes("c") > 0, "a changed compiler is probed again")
    check(probes("d") == again, "once")
    with open(os.path.join(bindir, "ld.gold"), "w", encoding="utf-8") as f:
        f.write("#!/bin/sh\nexit 1\n")
    os.chmod(os.path.join(bindir, "ld.gold"), 0o755)
    check(probes("e") > 0, "a new linker is noticed")
    print("ok: shared toolchain cache")


def test_lto(wind, work):
    """[configs] lto: a function from a static library is inlined into the
    program, every compiler here links it, and builds repeat byte for byte."""
    if WINDOWS:
        compilers = [None]
    else:
        compilers = [c for c, exe in (("gcc", "g++"), ("clang", "clang++")) if shutil.which(exe) and not (MAC and c == "gcc")]
    for compiler in compilers:
        root = os.path.join(work, f"lto-{compiler or 'default'}")
        write(root, {
            "windhover.toml": """
                format = 1
                [project]
                name = "lto"
                [configs.release]
                lto = "thin"
                debug_info = "none"
                [target.lib]
                type = "static"
                sources = ["lib.cpp"]
                [target.app]
                type = "executable"
                sources = ["main.cpp"]
                deps = ["lib"]
                [target.lib_test]
                type = "test"
                sources = ["main.cpp"]
                deps = ["lib"]
            """,
            "lib.cpp": "int lto_value(int x) { return x * 6; }\n",
            "main.cpp": "#include <cstdio>\nint lto_value(int);\n"
                        'int main() { std::printf("%d\\n", lto_value(7)); }\n',
        })
        env = dict(os.environ)
        if compiler:
            env["WINDHOVER_TOOLCHAIN"] = compiler
        exe = os.path.join(root, "out", "release", "bin", "app" + (".exe" if WINDOWS else ""))
        images = []
        for _ in range(2):
            run(wind, root, "clean", "--all", env=env)
            out = run(wind, root, "build", "-c", "release", env=env)
            check(program(root, "release", "app") == "42", f"lto ({compiler}): program")
            with open(exe, "rb") as f:
                images.append(f.read())
        check(images[0] == images[1], f"lto ({compiler}): two clean builds differ")
        if not WINDOWS and "lto is off" not in out:
            code = subprocess.run(["objdump", "-d", exe], capture_output=True, text=True).stdout
            check("main>:" in code and not re.search(r"\b(call|bl)\w*\s.*lto_value", code), f"lto ({compiler}): lib was not inlined:\n{out}")
        if sys.platform.startswith("linux") and "lto is off" not in out:
            check(program(root, "release", "lib_test") == "42", f"lto ({compiler}): test program")
            with open(os.path.join(root, "out", "release", "build.ninja"), encoding="utf-8") as f:
                fat = "-ffat-lto-objects" in f.read()
            check(fat or compiler != "gcc", "lto (gcc): no objects for links without LTO")
            code = subprocess.run(["objdump", "-d", exe.replace("app", "lib_test")], capture_output=True, text=True).stdout
            check(not fat or re.search(r"\b(call|bl)\w*\s.*lto_value", code), f"lto ({compiler}): the test program was linked with LTO")
            check(out.count("CXX main.cpp") == 1, f"lto ({compiler}): a source was compiled twice:\n{out}")
        print(f"ok: lto ({compiler or 'default'}{', no LTO linker' if 'lto is off' in out else ''})")


def test_component(wind, work):
    """[configs] link_mode = "component": static libraries become DLLs or
    shared objects without changes to the code, and an edit inside one relinks
    that one alone."""
    root = os.path.join(work, "component")
    manifest = """
        format = 1
        [project]
        name = "component"
        [configs.debug]
        link_mode = "component"
        [target.flags]
        type = "static"
        public.defines = ["FLAGS=1"]
        [target.quiet]
        type = "static"
        sources = ["quiet.cpp"]
        [target.core]
        type = "static"
        sources = ["core.cpp", "data.c"]
        public_deps = ["flags"]
        deps = ["quiet"]
        [target.mid]
        type = "static"
        sources = ["mid.cpp"]
        deps = ["core"]
        [target.gen]
        type = "executable"
        host_tool = true
        sources = ["gen.cpp"]
        deps = ["mid"]
        [target.app]
        type = "executable"
        sources = ["main.cpp"]
        deps = ["mid", "core"]
        [[target.app.generate]]
        name = "value"
        tool = "gen"
        args = ["${out:value.h}"]
        outputs = ["value.h"]
    """
    write(root, {
        "windhover.toml": manifest,
        "quiet.cpp": "static int unused() { return 1; }\nstatic int (*volatile keep)() = unused;\n",
        "core.h": """
            #pragma once
            #include <string>
            struct Shape {
                virtual ~Shape();
                virtual std::string name() const;
                int sides() const { return 4; }
            };
            template <class T> T twice(T x) { return x + x; }
            extern template int twice<int>(int);
            extern "C" int c_value(void);
            int core_value();
        """,
        "core.cpp": """
            #include "core.h"
            Shape::~Shape() = default;
            std::string Shape::name() const { return "shape"; }
            template int twice<int>(int);
            int core_value() { return 1; }
        """,
        "data.c": "int tentative;\nint c_value(void) { return 5 + tentative; }\n",
        "mid.cpp": '#include "core.h"\nint mid_value() { return core_value() * 10; }\n',
        "gen.cpp": """
            #include <cstdio>
            int mid_value();
            int main(int, char** argv) {
                std::FILE* f = std::fopen(argv[1], "wb");
                std::fprintf(f, "#define GENERATED %d\\n", mid_value());
                std::fclose(f);
            }
        """,
        "main.cpp": """
            #include "core.h"
            #include "value.h"
            #include <cstdio>
            int mid_value();
            struct Square : Shape {
                std::string name() const override { return "square+" + Shape::name(); }
            };
            int main() {
                Square s;
                const Shape& r = s;
                std::printf("%s %d %d %d %d %d\\n", r.name().c_str(), s.sides(), twice(3), c_value(), mid_value(), GENERATED);
            }
        """,
    })

    def links(out):
        return {os.path.basename(s.split()[1]).removeprefix("lib").split(".")[0]
                for s in steps_of(out) if s.startswith("LINK ")}

    out = run(wind, root, "build")
    check(links(out) >= {"core", "mid", "quiet", "app", "gen"}, f"component: libraries were not linked as shared ones:\n{out}")
    check(program(root, "debug", "app") == "square+shape 4 6 5 10 10", f"component: app printed {program(root, 'debug', 'app')!r}")
    out = run(wind, root, "build")
    check("no work to do" in out, f"component: a second build did something:\n{out}")

    # Only core is linked again, but what a program generates may change with
    # the libraries it loads.
    text = open(os.path.join(root, "core.cpp"), encoding="utf-8").read()
    write(root, {"core.cpp": text.replace("return 1;", "return 2;")})
    out = run(wind, root, "build")
    # Where there is no interface to compare yet (Mach-O), all users are linked again.
    check("core" in links(out) and (MAC or not links(out) & {"mid", "gen", "quiet"}), f"component: an edit relinked users:\n{out}")
    check(program(root, "debug", "app") == "square+shape 4 6 5 20 20", f"component: after an edit: {program(root, 'debug', 'app')!r}\n{out}")
    write(root, {"core.cpp": text.replace("return 1;", "return 2;") + "int core_more() { return 3; }\n"})
    out = run(wind, root, "build")
    check({"core", "mid", "app"} <= links(out), f"component: a new function did not relink users:\n{out}")
    out = run(wind, root, "build")
    check("no work to do" in out, f"component: a no-op build after edits did something:\n{out}")

    if WINDOWS:
        write(root, {"core.cpp": text + "int shared_variable = 7;\n",
                     "mid.cpp": "extern int shared_variable;\nint mid_value() { return shared_variable; }\n"})
        out = run(wind, root, "build", expect=1)
        check("E4103" in out and "'mid' uses the variable" in out and "library 'core'" in out, f"component: no E4103:\n{out}")
        for setting, why in (('lto = "thin"', "lto"), ('runtime = "static-debug"', "a static runtime")):
            write(root, {"windhover.toml": manifest.replace("[configs.debug]", "[configs.debug]\n        " + setting)})
            out = run(wind, root, "build")
            check(f"does not work with {why} " in out and "core" not in links(out), f"component with {setting}:\n{out}")
    print("ok: component")


def test_component_auto(wind, work):
    """link_mode = "auto": shared libraries when many programs use one, and
    static ones again when that does not link."""
    if WINDOWS or MAC:
        return  # libraries stay static there
    root = os.path.join(work, "component-auto")
    def manifest(programs):
        return """
            format = 1
            [project]
            name = "auto"
            [configs.debug]
            link_mode = "auto"
            [target.core]
            type = "static"
            sources = ["core.cpp"]
        """ + "".join(f"""
            [target.t{i}]
            type = "test"
            sources = ["t{i}.cpp"]
            deps = ["core"]
        """ for i in range(programs))
    core = "int core() { return 1; }\n"
    write(root, {"windhover.toml": manifest(7), "core.cpp": core,
                 **{f"t{i}.cpp": f"int core();\nint main() {{ return core() - 1 + {i} * 0; }}\n" for i in range(8)}})
    linked = lambda out: sum(s.startswith("LINK ") for s in steps_of(out))
    out = run(wind, root, "build")
    check(linked(out) == 7, f"auto: 7 programs should link statically:\n{out}")
    write(root, {"windhover.toml": manifest(8)})
    out = run(wind, root, "test")
    check(linked(out) == 9 and "8 passed" in out, f"auto: 8 programs should share core:\n{out}")
    write(root, {"core.cpp": core.replace("return 1", "return 2 - 1")})
    out = run(wind, root, "test")
    check(linked(out) <= 1 and "8 passed" in out, f"auto: an edit relinked the programs:\n{out}")
    # The library now needs a variable of the program, which a shared one cannot have.
    hidden = '__attribute__((visibility("hidden"))) '
    write(root, {"windhover.toml": manifest(7)})
    run(wind, root, "build")
    write(root, {"windhover.toml": manifest(8), "core.cpp": core,
                 **{f"t{i}.cpp": f"int core();\n{hidden}int mine = 1;\nint main() {{ return core() - mine; }}\n" for i in range(8)}})
    out = run(wind, root, "test")
    check("stay static" not in out and "8 passed" in out, f"auto: core should be shared:\n{out}")
    write(root, {"core.cpp": "extern int mine;\nint core() { return mine; }\n"})
    out = run(wind, root, "test")
    check("the libraries stay static" in out and "8 passed" in out, f"auto: did not go back to static libraries:\n{out}")
    out = run(wind, root, "build")
    check("no work to do" in out, f"auto: a build after going back did something:\n{out}")
    # An error of the user's own is shown, and is no reason to stay static.
    run(wind, root, "clean")
    write(root, {"core.cpp": "int nowhere();\nint core() { return nowhere(); }\n"})
    out = run(wind, root, "build", expect=1)
    check("nowhere" in out and "stay static" not in out, f"auto: the link error is missing:\n{out}")
    write(root, {"core.cpp": core})
    out = run(wind, root, "test")
    check(linked(out) >= 9 and "8 passed" in out, f"auto: core is not shared after the error was fixed:\n{out}")
    print("ok: component auto")


def test_symlinked_root(wind, work):
    """The same project folder under two names: a build under one must not
    delete files that the plan of the other just wrote."""
    if WINDOWS:
        return  # links need a privilege there
    root, link = os.path.join(work, "linked-root"), os.path.join(work, "linked-root-too")
    write(root, {"windhover.toml": """
        format = 1
        [project]
        name = "l"
        [target.l]
        type = "static"
        sources = ["a.cpp", "b.cpp"]
        std_pch = true
        """, "a.cpp": "#include <vector>\n#include <string>\nint a() { return static_cast<int>(std::vector<std::string>().size()); }\n",
        "b.cpp": "#include <vector>\n#include <string>\nstd::vector<std::string> b;\n"})
    if not os.path.islink(link):
        os.symlink(root, link)
    for i, where in enumerate((root, link, root)):
        with open(os.path.join(root, "windhover.toml"), "a", encoding="utf-8") as f:
            f.write(f'defines = ["PLAN={i}"]\n' if i == 0 else f"# planned again {i}\n")
        run(wind, work, "-C", where, "build")
        wrappers = glob.glob(os.path.join(root, "out", "debug", "pch", "std-*", "windhover_pch.hxx"))
        check(len(wrappers) == 1, f"precompiled header wrappers after build {i}: {wrappers}")
    print("ok: symlinked root")


def test_ahead(wind, work):
    """`wind ahead`: a build after saving the text that was compiled takes
    that object, which is the one the build would have made."""
    root = os.path.join(work, "ahead")
    write(root, {"windhover.toml": """
        format = 1
        [project]
        name = "ahead"
        [target.ahead]
        type = "executable"
        sources = ["src/*.cpp"]
        """ + ("""
        [configs.debug]
        debug_info = "none"  # clang-cl writes its own command line into it, and ahead adds an option
        """ if WINDOWS else ""), "src/v.h": "#pragma once\ninline int v() { return 1; }\n",
        "src/main.cpp": '#include "v.h"\nint main() { return v() - 1; }\n'})
    env = dict(os.environ)
    if WINDOWS and shutil.which("clang-cl"):
        env.setdefault("WINDHOVER_TOOLCHAIN", "clang-cl")  # MSVC cannot do this
    build = lambda: run(wind, root, "build", env=env)
    build()
    def ahead(text):
        p = subprocess.run([wind, "-C", root, "ahead", os.path.join(root, "src", "main.cpp")], input=text.encode(), capture_output=True, env=env)
        out = (p.stdout + p.stderr).decode()
        check(p.returncode == 0, f"ahead failed:\n{out}")
        return "1 object compiled ahead" in out
    def objects():
        found = {}
        for d, _, names in os.walk(os.path.join(root, "out", "debug", "obj")):
            for n in names:
                if n.endswith((".o", ".dwo", ".obj")):
                    with open(os.path.join(d, n), "rb") as f:
                        found[n] = f.read()
                    if n.endswith(".obj"):  # COFF: when it was compiled
                        found[n] = found[n][:4] + found[n][8:]
        return found
    texts = [f'#include "v.h"\r\nint main() {{ return {i} * (v() - 1); }}\r\n' for i in range(1, 6)]
    if not ahead(texts[0]):
        check(env.get("WINDHOVER_TOOLCHAIN") != "clang-cl", "ahead: nothing compiled with clang-cl")
        print("ok: ahead (not with this compiler)")
        return
    write(root, {"src/main.cpp": texts[0]})
    out = build()
    check("(compiled while you typed)" in out and not any(s.startswith("CXX") for s in steps_of(out)), f"ahead: not used:\n{out}")
    check("no work to do" in build(), "ahead: the next build did something")
    got = objects()
    write(root, {"src/main.cpp": texts[1]})
    build()
    write(root, {"src/main.cpp": texts[0]})
    build()
    check(objects() == got, "ahead: another object than a build makes")
    # Not used: other text saved, a header changed since, text with errors.
    check(ahead(texts[2]), "ahead: not compiled")
    write(root, {"src/main.cpp": texts[3]})
    check("CXX src/main.cpp" in steps_of(build()), "ahead: used for other text")
    check(ahead(texts[4]), "ahead: not compiled")
    time.sleep(0.05)
    write(root, {"src/main.cpp": texts[4], "src/v.h": "#pragma once\ninline int v() { return 1 + 0 * 7; }\n"})
    check("CXX src/main.cpp" in steps_of(build()), "ahead: used though a header changed")
    check(not ahead("int main( {"), "ahead: text with an error compiled")
    print("ok: ahead")


def test_own_cache_portable(wind, work):
    """[cache] portable (Doc 7 §7.6): two checkouts at different paths share
    one cache; the second builds entirely from it and gets the same program;
    its depfiles name its own files, so a header edit there still rebuilds.
    MSVC's debug info names the folder, so there each folder links its own."""
    base = os.path.join(work, "portable")
    cache_dir = os.path.join(base, "cache")
    env = dict(os.environ, WINDHOVER_CACHE_DIR=cache_dir)
    def go(root, *args, expect=0):
        p = subprocess.run([wind, *args], cwd=root, capture_output=True, text=True, env=env)
        out = p.stdout + p.stderr
        check(p.returncode == expect, f"wind {' '.join(args)} in {root} exited {p.returncode}:\n{out}")
        return out
    roots = [os.path.join(base, "one", "a"), os.path.join(base, "two", "deeper", "b")]
    for root in roots:
        write(root, {
            "windhover.toml": """
                format = 1
                [project]
                name = "pt"
                [cache]
                backend = "windhover"
                portable = true
                [target.lib]
                type = "static"
                sources = ["src/l*.cpp"]
                includes = ["inc"]
                [target.app]
                type = "executable"
                sources = ["src/main.cpp"]
                deps = ["lib"]
                includes = ["inc"]
            """,
            "inc/h.h": "#pragma once\ninline int base() { return 40; }\n",
            "src/l1.cpp": '#include "h.h"\nint l1() { return base() + 1; }\n',
            "src/l2.cpp": '#include "h.h"\nint l2() { return base() + 1; }\n',
            "src/main.cpp": '#include <cstdio>\nint l1(); int l2();\nint main() { std::printf("%d %s\\n", l1() + l2(), __FILE__); }\n',
        })
    time.sleep(0.2)  # headers written within 100 ms of a compile are not stored
    out = go(roots[0], "build")
    n = 5 if MAC else 4  # thin archives and MSVC's incremental links are not stored
    check(WINDOWS or f"{n} stored" in out, f"first checkout:\n{out}")
    out = go(roots[1], "build")
    check("CXX" not in out and f"cache: {3 if WINDOWS else n} hits" in out, f"the second checkout did not build from the cache:\n{out}")
    apps = [os.path.join(r, "out", "debug", "bin", "app" + EXE) for r in roots]
    if WINDOWS:
        with open(apps[1].replace(".exe", ".pdb"), "rb") as f:
            names = f.read().lower()
        for name in ("src/l1.cpp", "src/main.cpp", "inc/h.h"):
            for i, root in enumerate(roots):
                path = os.path.normpath(os.path.join(root, name))
                check((path.lower().encode() in names) == (i == 1), f"the debug info of the second checkout and {path}")
    else:
        with open(apps[0], "rb") as f1, open(apps[1], "rb") as f2:
            check(f1.read() == f2.read(), "the two checkouts produced different programs")
    p = subprocess.run([apps[1]], capture_output=True, text=True)
    check(p.stdout.strip().replace("\\", "/") in ("82 src/main.cpp", "82 ./src/main.cpp"), f"app printed {p.stdout!r}")
    # What was made in the other folder is what would be made here.
    shutil.rmtree(os.path.join(roots[1], "out"))
    env["WINDHOVER_CACHE_VERIFY"] = "1"
    out = go(roots[1], "build")
    check("mismatch" not in out, out)
    env["WINDHOVER_CACHE_VERIFY"] = "0"
    time.sleep(0.05)
    write(roots[1], {"inc/h.h": "#pragma once\ninline int base() { return 50; }\n"})
    out = go(roots[1], "build")
    check("CXX src/l1.cpp" in out and "CXX src/l2.cpp" in out, f"a header edit in the second checkout did not rebuild:\n{out}")
    p = subprocess.run([apps[1]], capture_output=True, text=True)
    check(p.stdout.startswith("102 "), f"after the edit: {p.stdout!r}")
    out = go(roots[1], "explain", "--cache")
    check(f"{n} of 5 steps are cacheable" in out and "keys: portable" in out, out)
    check(roots[1] not in out, f"explain --cache lists the project root as machine-specific:\n{out}")
    out = go(roots[1], "explain", "app")
    check(WINDOWS or "cache:   cached (all declared inputs)" in out and "key:     portable" in out, out)

    # Absolute keys (portable = false): the second checkout shares nothing.
    for root in roots:
        with open(os.path.join(root, "windhover.toml"), encoding="utf-8") as f:
            text = f.read()
        with open(os.path.join(root, "windhover.toml"), "w", encoding="utf-8") as f:
            f.write(text.replace("portable = true", "portable = false"))
        shutil.rmtree(os.path.join(root, "out"))
    write(roots[1], {"inc/h.h": "#pragma once\ninline int base() { return 40; }\n"})
    time.sleep(0.2)
    go(roots[0], "build")
    out = go(roots[1], "build")
    check("cache: 0 hits" in out, f"absolute keys were shared across checkouts:\n{out}")


def test_own_cache_pch(wind, work):
    """Precompiled headers go into the own cache (Doc 6 §6.6): a clean rebuild
    restores the PCH, so the compiles that use it hit too."""
    root = os.path.join(work, "pch_cache")
    store = os.path.join(work, "pch_cache_store")
    for d in (root, store):
        shutil.rmtree(d, ignore_errors=True)
    env = dict(os.environ, WINDHOVER_CACHE_DIR=store)
    def go(*args):
        p = subprocess.run([wind, *args], cwd=root, capture_output=True, text=True, env=env)
        check(p.returncode == 0, f"wind {' '.join(args)}:\n{p.stdout}{p.stderr}")
        return p.stdout + p.stderr
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "pchc"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            pch = "src/pch.h"
            [cache]
            backend = "windhover"
        """,
        "src/pch.h": "#pragma once\n#include <vector>\n#include <string>\n",
        "src/a.cpp": '#include "pch.h"\n#ifndef EXTRA\n#define EXTRA 0\n#endif\n'
                     'int a() { return (int)std::vector<std::string>{"x"}.size() + EXTRA; }\n',
        "src/main.cpp": '#include "pch.h"\n#include <cstdio>\nint a();\nint main() { std::printf("%d\\n", a()); }\n',
    })
    time.sleep(0.2)  # sources older than the cache's 100 ms racy guard
    out = go("build")
    check("cache: 0 hits" in out, f"first build:\n{out}")
    go("clean")
    out = go("build")
    with open(os.path.join(root, "out", "debug", "cache-status.txt"), encoding="utf-8") as f:
        status = f.read()
    # (Named by the first output; with MSVC that is the PCH's object.)
    check(any(l.startswith("H ") and "/windhover_pch." in l.replace("\\", "/") for l in status.splitlines()),
          f"PCH not restored:\n{status}\n{out}")
    check(" 0 stored" in out, f"clean rebuild should be all hits:\n{out}")
    check(program(root, "debug", "app") == "1", "own cache with a PCH: restored program")

    # Nothing was compiled, so the header's file stayed in the cache. The first
    # compile brings it back, and nothing else is compiled for that.
    def pch_file():
        return next(os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, "out"))
                    for f in fs if f.endswith((".gch", ".pch")))
    with open(os.path.join(root, "src", "a.cpp"), encoding="utf-8") as f:
        source = f.read()
    def edit(i, *args):
        write(root, {"src/a.cpp": source + f"int unused{i}() {{ return {i}; }}\n"})
        time.sleep(0.2)
        out = go("build", *args)
        check("CXX src/a.cpp" in out and "CXX src/main.cpp" not in out, f"after an edit of a.cpp:\n{out}")
        check(os.path.getsize(pch_file()) > 10000, "the precompiled header is not there after a compile")
        check("ignored" not in out and "not a PCH" not in out, f"compiled without its precompiled header:\n{out}")
        check(program(root, "debug", "app") == "1", "own cache with a PCH: program after an edit")
    check(os.path.getsize(pch_file()) < 1000, "the precompiled header was restored though nothing reads it")
    edit(1)
    check("no work to do" in go("build"), "a build after the header came back")
    go("clean")
    go("build")
    check(os.path.getsize(pch_file()) < 1000, "the precompiled header was restored though nothing reads it")
    edit(2, "--explain")
    if not WINDOWS:  # there, what is compiled with another build of the header does not fit it
        go("clean")
        go("build")
        go("cache", "clear")
        edit(3)
    write(root, {"src/a.cpp": source})
    time.sleep(0.2)
    go("clean")  # after `cache clear`: store everything again
    go("build")

    # Another header and back again: the first PCH and its objects return as a set.
    header = "#pragma once\n#include <vector>\n#include <string>\n"
    write(root, {"src/pch.h": header + "#define EXTRA 1\nstruct Extra { int v = 1; };\n"})
    time.sleep(0.2)
    go("build")
    check(program(root, "debug", "app") == "2", "own cache with a PCH: program after the header edit")
    write(root, {"src/pch.h": header})
    time.sleep(0.2)
    out = go("build")
    check("cache: 3 hits" in out or "cache: 4 hits" in out, f"the earlier header should hit again:\n{out}")
    check(program(root, "debug", "app") == "1", "own cache with a PCH: program after going back")

    # The PCH's file is gone from the cache, objects made with it are not: the
    # PCH is built again, and what it is linked with must fit it.
    blobs = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(store, "cas")) for f in fs]
    size = max(os.path.getsize(b) for b in blobs)
    for b in blobs:
        if os.path.getsize(b) > size / 2:
            os.remove(b)
    go("clean")
    out = go("build")
    check(program(root, "debug", "app") == "1", "own cache with a PCH: program with a rebuilt PCH")
    # link.exe drops the debug info of objects made with another build of the PCH (LNK4206).
    check("LNK4" not in out, f"objects do not fit the rebuilt PCH:\n{out}")
    print("ok: own cache with a PCH")


def test_pch_elsewhere(wind, work):
    """Portable cache keys with precompiled headers: a checkout at another path,
    or on another machine, compiles nothing that the first one did. GCC's files
    name no folder, so the first edit there does not precompile again either.
    With MSVC the objects from there must fit a header precompiled here."""
    server = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "http_cache_server.py")],
                              stdout=subprocess.PIPE, text=True)
    base = os.path.join(work, "pch_elsewhere")
    shutil.rmtree(base, ignore_errors=True)
    big = "#pragma once\n#include <vector>\n" + "".join(f"inline int big{i}() {{ return {i}; }}\n" for i in range(14000))
    files = {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "elsewhere"
            [cache]
            backend = "windhover"
            remote = "http://127.0.0.1:{int(server.stdout.readline())}"
            [defaults]
            std_pch = true
            project_pch = true
            [target.part]
            type = "static"
            sources = ["src/s*.cpp"]
            [target.app]
            type = "executable"
            sources = ["src/main.cpp"]
            deps = ["part"]
        """,
        "src/big.h": big + "inline const char* here() { return __FILE__; }\n",
        **{f"src/s{i}.cpp": f'#include "big.h"\nint s{i}() {{ return big{i}(); }}\n' for i in range(12)},
        "src/s12.cpp": '#include "big.h"\nconst char* there() { return here(); }\n',
        # Without big.h: only the library asks for its object.
        "src/main.cpp": '#include <cstdio>\nint s1();\nconst char* there();\nint main() { std::printf("%d %s", s1(), there()); }\n',
    }
    clean_env = {k: v for k, v in os.environ.items() if k not in ("CI", "TF_BUILD", "JENKINS_URL", "WINDHOVER_CACHE_MODE")}

    def build(root, cache, **more):
        env = dict(clean_env, WINDHOVER_CACHE_DIR=os.path.join(base, cache), WINDHOVER_CACHE_VERIFY="0", **more)
        p = subprocess.run([wind, "build"], cwd=root, capture_output=True, text=True, env=env)
        check(p.returncode == 0, f"build in {root}:\n{p.stdout}{p.stderr}")
        return p.stdout + p.stderr

    def edited_object(root, cache, **more):
        write(root, {"src/s2.cpp": files["src/s2.cpp"] + "int more() { return 1; }\n"})
        time.sleep(0.2)
        out = build(root, cache, **more)
        check("CXX src/s2.cpp" in out and "src/s3.cpp" not in out and "ignored" not in out and "LNK4" not in out, f"after an edit in {root}:\n{out}")
        with open(os.path.join(root, "out", "debug", "cache-status.txt"), encoding="utf-8") as f:
            made = [l for l in f.read().splitlines() if l.startswith(("S", "U")) and (".gch" in l or "windhover_pch" in l)]
        name = next(os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, "out", "debug", "obj"))
                    for f in fs if f.endswith(("_s2.o", "_s2.obj")))
        with open(name, "rb") as f:
            return f.read(), made

    try:
        one, two, three = roots = [os.path.join(base, d) for d in ("one", os.path.join("deeper", "two"), "three")]
        for root in roots:
            write(root, files)
        time.sleep(0.2)
        out = build(one, "cache1", CI="true")
        gcc = "with GCC " in out
        check("PCH src/big.h" in out, f"big.h is not precompiled:\n{out}")
        # (Nothing of these is uploaded: each cache has to compile it itself.)
        expected, _ = edited_object(one, "cache2")
        for root, cache in ((two, "cache1"), (three, "cache3")):
            out = build(root, cache)
            check((WINDOWS or " 0 stored" in out) and "CXX " not in out and "LNK4" not in out, f"{root} did not build from the cache:\n{out}")
            check(program(root, "debug", "app").replace("\\", "/").removeprefix("1 ").removeprefix("./") == "src/big.h", f"__FILE__ in a precompiled header: {program(root, 'debug', 'app')}")
            again, made = edited_object(root, cache)
            check(WINDOWS or again == expected, f"another object in {root}")
            check(not WINDOWS or made, f"not precompiled again in {root}")
            check(not (gcc and made), f"precompiled again in {root}: {made}")
    finally:
        server.kill()
        server.wait()
    print("ok: precompiled headers in other checkouts")


def test_helpers(wind, work):
    """build --with <host>: another computer (here a stand-in for ssh with a home
    of its own) compiles, too. Its objects are the ones made here, its cache is
    used, and whatever goes wrong there is done here."""
    base = os.path.join(work, "helpers")
    shutil.rmtree(base, ignore_errors=True)
    os.makedirs(os.path.join(base, "bin"))
    fake = os.path.join(base, "bin", "ssh" + EXE)
    if WINDOWS:
        desk = os.path.join(base, "desk").replace("\\", "/")
        os.makedirs(desk)
        stand_in = os.path.join(base, "stand-in")
        write(stand_in, {
            "windhover.toml": """
                format = 1
                [project]
                name = "ssh"
                [target.ssh]
                type = "executable"
                sources = ["ssh.cpp"]
            """,
            "ssh.cpp": f"""
                #include <cstdlib>
                #include <cstring>
                #include <filesystem>
                #include <string>
                int main(int, char** argv) {{
                    const bool scp = std::string(*argv).find("scp") != std::string::npos;
                    while (std::strcmp(*argv, "--")) ++argv;
                    if (scp) return !std::filesystem::copy_file(argv[1], "{desk}/" + std::string(argv[2]).substr(5));
                    if (std::strcmp(argv[1], "desk")) return 255;
                    _putenv_s("USERPROFILE", "{desk}");
                    _putenv_s("LOCALAPPDATA", "{desk}/AppData/Local");
                    _putenv_s("WINDHOVER_CACHE_DIR", "{desk}/store");
                    _putenv_s("WINDHOVER_HELPERS", "");
                    return std::system(argv[2]);
                }}
            """,
        })
        run(wind, stand_in, "build")
        for name in ("ssh.exe", "scp.exe"):
            shutil.copy(os.path.join(stand_in, "out", "debug", "bin", "ssh.exe"), os.path.join(base, "bin", name))
    else:
        with open(fake, "w", encoding="utf-8") as f:
            f.write(textwrap.dedent(f"""\
                #!/bin/sh
                while [ "$1" != -- ]; do shift; done
                [ "$2" = desk ] || exit 255
                export HOME={base}/desk WINDHOVER_CACHE_DIR={base}/desk/store
                unset XDG_CACHE_HOME WINDHOVER_HELPERS
                mkdir -p "$HOME" && cd "$HOME" && exec sh -c "$3"
                """))
        os.chmod(fake, 0o755)
    root = os.path.join(base, "here")
    n = 150 if WINDOWS else 40  # starting PowerShell there takes seconds
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "helped"
            [cache]
            backend = "windhover"
            portable = true
            [tools.python]
            find = ["python3", "python"]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            pch = "src/all.h"
            [[target.app.generate]]
            name = "value"
            tool = "python"
            args = ["${in:tools/gen.py}", "${out:value.h}"]
            outputs = ["value.h"]
        """,
        "tools/gen.py": "import sys\nopen(sys.argv[1], 'w').write('#define VALUE 2\\n')\n",
        "src/all.h": "#pragma once\n#include <map>\n#include <string>\n#include <vector>\n",
        "src/part.h": "#pragma once\ninline const char* where() { return __FILE__; }\n",
        **{f"src/s{i}.cpp": f'#include "all.h"\n#include "part.h"\n#include "value.h"\n'
                            f'int s{i}() {{ std::map<int, std::string> m{{{{{i}, where()}}}}; return (int)m.size() * VALUE; }}\n' for i in range(n)},
        "src/main.cpp": "#include <cstdio>\n" + "".join(f"int s{i}();\n" for i in range(n)) +
                        "int main() { std::printf(\"%d\", " + " + ".join(f"s{i}()" for i in range(n)) + "); }\n",
    })
    time.sleep(0.2)
    env = dict(os.environ, PATH=os.path.join(base, "bin") + os.pathsep + os.environ["PATH"], WINDHOVER_CACHE_VERIFY="0")

    def build(store, *args, expect=0):
        return run(wind, root, "build", "-j1", *args, expect=expect, env=dict(env, WINDHOVER_CACHE_DIR=os.path.join(base, store)))

    def objects():
        found = {}
        for d, _, fs in os.walk(os.path.join(root, "out", "debug", "obj")):
            for name in fs:
                if name.endswith((".o", ".obj")):
                    with open(os.path.join(d, name), "rb") as f:
                        found[name] = f.read()
        return found

    build("store1")
    expected = objects()
    run(wind, root, "clean")
    out = build("store2", "--with", "desk")
    there = re.search(r"desk: (\d+) compiled there, 0 from its cache", out)
    check(there and int(there[1]) > 0 and "done here after all" not in out, f"desk did not help:\n{out}")
    # (MSVC's name the folder they were made in.)
    check(WINDOWS or objects() == expected, "the other computer made other objects")
    check("LNK4" not in out, f"debug information is lost:\n{out}")
    check(program(root, "debug", "app") == str(2 * n), "wrong output")
    check("no work to do" in build("store2", "--with", "desk"), "the second build does something")

    # What it compiled is in its cache now.
    run(wind, root, "clean")
    out = build("store3", "--with", "desk")
    # Other files may go there this time; none is compiled there twice.
    again = re.search(r"desk: (\d+) compiled there, (\d+) from its cache", out)
    check(again and int(again[2]) > 0 and int(again[1]) <= n + 1 - int(there[1]), f"its cache was not used ({there[1]} compiled there before):\n{out}")

    # A header edit goes there as well; an error is reported here.
    write(root, {"src/part.h": "#pragma once\ninline const char* where() { return nullptr + 1; }\n"})
    time.sleep(0.2)
    out = build("store3", "--with", "desk", expect=1)
    check((os.path.join(os.path.normpath(root), "src", "part.h") + "(2," if WINDOWS else "src/part.h:2") in out and "helper" + os.sep + "projects" not in out, f"the error does not name this project's file:\n{out}")
    write(root, {"src/part.h": "#pragma once\ninline const char* where() { return \"new\"; }\n",
                 "tools/gen.py": "import sys\nopen(sys.argv[1], 'w').write('#define VALUE 3\\n')\n"})
    time.sleep(0.2)
    out = build("store3", "--with", "desk", "--with", "nobody")
    check(re.search(r"desk: [1-9]\d* compiled there", out) and "nobody: not used" in out, f"after the edit:\n{out}")
    check(program(root, "debug", "app") == str(3 * n), "wrong output after the edit")
    print("ok: helpers")


def test_warm(wind, work):
    """warm builds origin's main branch in a checkout of its own; the build after a pull finds it all."""
    git = shutil.which("git")
    if not git:
        return
    base = os.path.join(work, "warm")
    shutil.rmtree(base, ignore_errors=True)
    os.makedirs(base)
    env = dict(os.environ, XDG_CACHE_HOME=os.path.join(base, "home"), LOCALAPPDATA=os.path.join(base, "home"), WINDHOVER_CACHE_DIR=os.path.join(base, "store"), WINDHOVER_CACHE_VERIFY="0")

    def g(where, *args):
        return subprocess.run([git, "-C", where, "-c", "user.name=t", "-c", "user.email=t@example.com", *args],
                              check=True, capture_output=True, text=True).stdout

    theirs = os.path.join(base, "theirs")
    write(theirs, {
        ".gitignore": "out/\n.windhover/\n",
        "game/windhover.toml": """
            format = 1
            [project]
            name = "warm"
            [cache]
            backend = "windhover"
            portable = true
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
        """,
        "game/src/part.h": "#pragma once\n#define VALUE 1\n",
        "game/src/a.cpp": '#include "part.h"\nint a() { return VALUE; }\n',
        "game/src/main.cpp": '#include <cstdio>\n#include "part.h"\nint a();\nint main() { std::printf("%d\\n", a() + VALUE); }\n',
    })
    g(theirs, "init", "-q", "-b", "trunk")
    g(theirs, "add", "-A")
    g(theirs, "commit", "-qm", "one")
    g(base, "clone", "-q", theirs, "mine")
    root = os.path.join(base, "mine", "game")
    time.sleep(0.2)
    run(wind, root, "build", env=env)
    if WINDOWS:  # an object of the same second is compiled again: link.exe would take it for the old one
        time.sleep(1)
    write(theirs, {"game/src/part.h": "#pragma once\n#define VALUE 2\n"})
    g(theirs, "commit", "-qam", "two")
    write(root, {"src/a.cpp": '#include "part.h"\nint a() { return VALUE; }  // mine\n'})
    before = g(root, "status", "--porcelain"), g(root, "rev-parse", "--abbrev-ref", "HEAD"), g(root, "rev-parse", "HEAD")
    # As from a git hook, which has GIT_DIR set.
    run(wind, root, "warm", env=dict(env, GIT_DIR=os.path.join(base, "mine", ".git"), GIT_WORK_TREE=os.path.join(base, "mine")))
    after = g(root, "status", "--porcelain"), g(root, "rev-parse", "--abbrev-ref", "HEAD"), g(root, "rev-parse", "HEAD")
    check(before == after, f"warm changed the checkout: {before} {after}")
    with open(os.path.join(root, "src", "a.cpp"), encoding="utf-8") as f:
        check("mine" in f.read(), "warm took an edit away")
    g(root, "checkout", "-q", "--", ".")
    g(root, "pull", "-q")
    time.sleep(0.2)
    out = run(wind, root, "build", env=env)
    check("CXX" not in out and re.search(r"cache: \d+ hits, 0 stored", out), f"the build after the pull compiles:\n{out}")
    check(program(root, "debug", "app") == "4", "wrong output")
    # Again, with another branch, and after somebody deleted the checkout.
    g(theirs, "checkout", "-qb", "next")
    write(theirs, {"game/src/part.h": "#pragma once\n#define VALUE 3\n"})
    g(theirs, "commit", "-qam", "three")
    out = run(wind, root, "warm", "next", env=env)
    check("CXX src/a.cpp" in out, f"next was not built:\n{out}")
    shutil.rmtree(os.path.join(base, "home", "windhover", "warm"))
    run(wind, root, "warm", env=env)
    check("finding refs/remotes/origin/none failed" in run(wind, root, "warm", "none", env=env, expect=1), "no error for a branch that is not there")
    print("ok: warm")


def test_shard(wind, work):
    """build --shard i/n: every machine compiles its part, and a build with
    their caches together compiles nothing."""
    root = os.path.join(work, "shard")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "shard"
            [cache]
            backend = "windhover"
            [target.lib]
            type = "static"
            sources = ["lib/*.cpp"]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            deps = ["lib"]
        """,
        **{f"lib/l{i}.cpp": f"int l{i}() {{ return {i}; }}\n" for i in range(5)},
        "src/a.cpp": "int a() { return 40; }\n",
        "src/main.cpp": "#include <cstdio>\nint a(); int l2();\nint main() { std::printf(\"%d\", a() + l2()); }\n",
    })
    time.sleep(0.2)
    env = dict(os.environ, WINDHOVER_CACHE_DIR=os.path.join(work, "shard_store"))
    shutil.rmtree(env["WINDHOVER_CACHE_DIR"], ignore_errors=True)
    compiled = []
    for i in (1, 2, 3):
        run(wind, root, "clean")
        out = run(wind, root, "build", "--shard", f"{i}/3", env=env)
        compiled += re.findall(r"CXX (\S+)", out)
        check("LINK" not in out, f"part {i} links:\n{out}")
    check(len(compiled) == len(set(compiled)), f"compiled twice: {sorted(compiled)}")
    run(wind, root, "clean")
    out = run(wind, root, "build", env=env)
    check("CXX" not in out and program(root, "debug", "app") == "42", f"the last build compiled something:\n{out}")
    for bad in ("0/2", "3/2", "2", "a/b"):
        run(wind, root, "build", "--shard", bad, expect=2)
    print("ok: shard")


def test_same_code(wind, work):
    """An optimized Clang compile whose code means the same after a header edit
    stops half way and reuses the object; one whose code changed does not."""
    if os.name == "nt" or not shutil.which("clang++"):
        print("same code: skipped (needs clang++ on Linux/macOS)")
        return
    root, store = os.path.join(work, "same_code"), os.path.join(work, "same_code_store")
    for d in (root, store):
        shutil.rmtree(d, ignore_errors=True)
    env = dict(os.environ, WINDHOVER_CACHE_DIR=store, WINDHOVER_TOOLCHAIN="clang")
    header = "#pragma once\ninline int used() { return %d; }\n%s"
    def build(value, extra=""):
        write(root, {"src/h.h": header % (value, extra)})
        time.sleep(0.2)
        out = run(wind, root, "build", "-c", "release", env=env)
        check(program(root, "release", "app") == str(value), f"program after an edit to {value}:\n{out}")
        return out
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "same"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            [configs.release]
            debug_info = "none"
            [cache]
            backend = "windhover"
        """,
        "src/a.cpp": '#include "h.h"\nint a() { return used(); }\n',
        "src/main.cpp": '#include "h.h"\n#include <cstdio>\nint a();\nint main() { std::printf("%d\\n", a()); }\n',
    })
    build(1)
    # A pragma can matter to every file: a new function would not compile them at all (adr-011).
    pragma = "#pragma pack()\n"
    build(1, pragma)
    out = build(1, 2 * pragma)
    check("2 only half compiled" in out, f"a pragma without effect in a header:\n{out}")
    out = build(2, 3 * pragma)
    check("(1 only half compiled" in out, f"main.cpp does not use what changed, a.cpp does:\n{out}")
    reused = []
    for d in (root, root):  # the objects are what a normal compile gives
        with open(next(os.path.join(p, f) for p, _, fs in os.walk(os.path.join(root, "out")) for f in fs if f.endswith("main.o")), "rb") as f:
            reused.append(f.read())
        shutil.rmtree(os.path.join(root, "out"))
        shutil.rmtree(store)
        build(2, 3 * pragma)
    check(reused[0] == reused[1], "the reused object differs from a fresh one")
    print("ok: same code")


def test_time_trace(wind, work):
    """build --time-trace (Doc 4 §4.B.6): Clang -ftime-trace per compile; the
    report lists the most expensive headers and the flame graph stacks them
    above each file. Sticky per config until --time-trace=off."""
    if os.name == "nt" or not shutil.which("clang++"):
        print("time trace: skipped (needs clang++ on Linux/macOS)")
        return
    root = os.path.join(work, "time_trace")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "tt"
            [toolchain]
            prefer = ["clang"]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            [cache]
            backend = "windhover"
        """,
        "src/a.cpp": '#include <map>\n#include <string>\nint a() { return (int)std::map<std::string, int>{{"x", 1}}.size(); }\n',
        "src/main.cpp": '#include <string>\nint a();\nint main() { return a() - 1; }\n',
    })
    env = dict(os.environ, WINDHOVER_CACHE_DIR=os.path.join(work, "time_trace_store"))
    env.pop("WINDHOVER_TOOLCHAIN", None)
    out = run(wind, root, "build", "--time-trace", "--flamegraph", env=env)
    check("not cached while it is on" in out, out)
    obj = os.path.join(root, "out", "debug", "obj", "app")
    traces = [f for f in os.listdir(obj) if f.endswith(".json")]
    check(len(traces) == 2, f"expected two trace files: {os.listdir(obj)}")
    report = run(wind, root, "report", env=env)
    check("Most expensive headers (2 traced compiles" in report, report)
    check("/string" in report, report)
    svg_path = os.path.join(work, "time-trace.svg")
    run(wind, root, "report", f"--flamegraph={svg_path}", env=env)
    with open(svg_path, encoding="utf-8") as f:
        svg = f.read()
    check("(codegen)" in svg and "/map" in svg, "flame graph without includes")
    # Sticky: a plain build (and report) keeps tracing, nothing rebuilds.
    out = run(wind, root, "build", env=env)
    check("no work to do" in out, out)
    # Off: compiles rebuild without -ftime-trace and the report drops the table.
    out = run(wind, root, "build", "--time-trace=off", env=env)
    check("CXX src/a.cpp" in out, out)
    report = run(wind, root, "report", env=env)
    check("Most expensive headers" not in report, report)
    print("ok: build --time-trace")


def test_templates(wind, work):
    """templates [--apply] (Doc 19 P9): repeated instantiations move into one
    source file; an edit that breaks a file leaves the project untouched."""
    env = dict(os.environ)
    if WINDOWS:
        env.setdefault("WINDHOVER_TOOLCHAIN", "clang-cl")
    else:
        env.pop("WINDHOVER_TOOLCHAIN", None)
    if not shutil.which("clang-cl" if WINDOWS else "clang++") and not os.environ.get("WINDHOVER_CLANG_DIR"):
        print("templates: skipped (needs Clang)")
        return
    root = os.path.join(work, "templates")
    # Enough generated work per instantiation that sharing it always shows.
    big = "".join(f"template <class T> T Table<T>::m{i}(T v) {{ std::map<int, T> m; m[{i}] = v; "
                  f"std::vector<T> s(3, v); std::sort(s.begin(), s.end(), [](const T& a, const T& b) {{ return a.x < b.x; }}); "
                  f"return m.at({i}).x < s[0].x ? v : s[0]; }}\n" for i in range(40))
    files = {
        "windhover.toml": """
            format = 1
            [project]
            name = "ti"
            [toolchain]
            prefer = ["clang"]
            [target.geo]
            type = "static"
            sources = ["geo/src/geo.cpp"]
            public.includes = ["geo/include"]
            [target.app]
            type = "executable"
            sources = ["app/*.cpp"]
            deps = ["geo"]
        """,
        "geo/include/geo.h": "#ifndef GEO_H\n#define GEO_H\n#include <algorithm>\n#include <map>\n#include <vector>\n"
                             "namespace geo {\nstruct V { double x = 0; };\n"
                             "template <class T> struct Table {\n" + "".join(f"T m{i}(T v);\n" for i in range(40)) + "};\n" + big +
                             "template <class T> int count(const std::vector<T>& v) { std::map<int, std::vector<T>> m; "
                             "m[1] = v; return (int)m[1].size(); }\n}\n#endif\n",
        "geo/src/geo.cpp": "#include <geo.h>\nint geo_version() { return 1; }\n",
        "app/main.cpp": "int f0(); int f1(); int f2(); int f3();\nint main() { return f0() + f1() + f2() + f3() - 8; }\n",
    }
    calls = "".join(f"t.m{i}(v);" for i in range(40))
    for i in range(4):
        files[f"app/f{i}.cpp"] = (f"#include <geo.h>\nint f{i}() {{ geo::Table<geo::V> t; geo::V v; {calls} "
                                  "return geo::count(std::vector<geo::V>(2)); }\n")
    write(root, files)
    out = run(wind, root, "templates", env=env, expect=2)
    check("--time-trace" in out, out)
    run(wind, root, "build", "--time-trace", env=env)
    out = run(wind, root, "templates", env=env)
    check("'geo' can instantiate once" in out and "class geo::Table<geo::V>  (geo/include/geo.h)" in out, out)

    def snapshot():
        return {f: open(os.path.join(root, f), encoding="utf-8").read() for f in ("windhover.toml", "geo/include/geo.h")}

    # A member specialized after the declaration no longer compiles.
    before = snapshot()
    good = files["app/f1.cpp"]
    write(root, {"app/f1.cpp": good.replace("int f1()", "template <> inline geo::V geo::Table<geo::V>::m0(geo::V v) { return v; }\nint f1()")})
    out = run(wind, root, "templates", "geo", "--apply", env=env, expect=1)
    check("nothing was changed" in out and "m0" in out and "including file" not in out, out)
    check(snapshot() == before and not os.path.exists(os.path.join(root, "geo/src/geo_templates.cpp")), "files changed by a failed --apply")

    write(root, {"app/f1.cpp": good})
    out = run(wind, root, "templates", "geo", "--apply", env=env)
    check("less compile time" in out and "wrote geo/src/geo_templates.cpp" in out, out)
    after = snapshot()
    check("extern template class geo::Table<geo::V>;" in after["geo/include/geo.h"] and after["geo/include/geo.h"].endswith("#endif\n"),
          after["geo/include/geo.h"][-600:])
    check('sources = ["geo/src/geo_templates.cpp", "geo/src/geo.cpp"]' in after["windhover.toml"], after["windhover.toml"])
    check(program_rc(root, "debug", "app") == 0, "program after --apply")
    out = run(wind, root, "templates", "geo", env=env)
    check("Table" not in out, f"already shared templates are listed again:\n{out}")
    print("ok: templates --apply")


def test_share_functions(wind, work):
    """templates --share (Doc 19): one object defines a repeated function for the
    others; an edit that ends the owner's own use repairs itself."""
    clang = os.environ.get("WINDHOVER_SHARE_CLANG") or os.path.join(os.environ.get("WINDHOVER_CLANG_DIR", "/nonexistent"), "bin", "clang++")
    probe = [clang, "-mllvm", "-kestrel-skip-functions=/dev/null", "-fsyntax-only", "-x", "c++", "/dev/null"]
    if WINDOWS or not os.path.exists(clang) or subprocess.run(probe, capture_output=True).returncode:
        print("share_functions: skipped (needs a Windhover Clang that can leave functions out)")
        return
    env = dict(os.environ, WINDHOVER_TOOLCHAIN="clang", PATH=os.path.dirname(clang) + os.pathsep + os.environ["PATH"])
    root = os.path.join(work, "share")
    use = "#include <box.h>\nint {0}() {{ return Box<int>{{{1}}}.twice(); }}\n"
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "share"
            [target.lib]
            type = "static"
            sources = ["lib/*.cpp"]
            public.includes = ["include"]
            [target.plugin]
            type = "shared"
            sources = ["plugin/*.cpp"]
            includes = ["include"]
            [target.app]
            type = "executable"
            sources = ["app/main.cpp"]
            deps = ["lib", "plugin"]
        """,
        "include/box.h": "#pragma once\ntemplate <class T> struct Box { T v; T get() const { return v; } "
                         "T twice() const { return get() + get(); } };\n",
        "lib/a.cpp": use.format("a", 1), "lib/b.cpp": use.format("b", 2), "lib/c.cpp": use.format("c", 3),
        # No program needs this file, so its message must never show.
        "lib/noise.cpp": "#include <cstdio>\n" + use.format("noise", 4) + "static int said = std::puts(\"noise\");\n",
        "plugin/p.cpp": use.format("p", 5), "plugin/q.cpp": use.format("q", 6),
        "app/main.cpp": "#include <cstdio>\nint a(); int b(); int c(); int p(); int q();\n"
                        "int main() { std::printf(\"%d\\n\", a() + b() + c() + p() + q()); }\n",
    })
    app = os.path.join(root, "out/debug/bin/app")

    def copies():
        out = {}
        for d, _, fs in os.walk(os.path.join(root, "out/debug/obj")):
            for f in fs:
                if f.endswith(".o"):
                    nm = subprocess.run(["nm", os.path.join(d, f)], capture_output=True, text=True).stdout
                    out[f.split("_", 1)[1]] = " W _ZNK3BoxIiE5twiceEv" in nm
        return out

    out = run(wind, root, "templates", "--share", env=env)
    check("wrote shared-functions.debug.txt" in out, out)
    check(subprocess.run([app], capture_output=True, text=True).stdout == "34\n", "wrong result with shared functions")
    had = copies()
    check(sum(had[f + ".o"] for f in ("a", "b", "c", "noise")) == 1 and not had["noise.o"], had)
    check(sum(had[f + ".o"] for f in "pq") == 1, had)
    check("no work to do" in run(wind, root, "build", env=env), "sharing broke the no-op build")
    with open(os.path.join(root, "out/debug/compile_commands.json"), encoding="utf-8") as f:
        check("-windhover-" not in f.read(), "compile_commands.json has options that clangd does not know")
    # The owners stop using it.
    for folder, names in (("lib", "abc"), ("plugin", "pq")):
        for f in names:
            if had[f + ".o"]:
                write(root, {f"{folder}/{f}.cpp": f"int {f}() {{ return 0; }}\n"})
    out = run(wind, root, "build", env=env)
    check("undefined" not in out, out)
    subprocess.run([app], capture_output=True, check=True)
    now = copies()
    check(all(now[f + ".o"] != had[f + ".o"] for f in "abcpq"), (had, now))
    # A new use of it, once nobody defines it for others.
    write(root, {"lib/d.cpp": use.format("d", 7), "app/main.cpp": "int d();\nint main() { return d() - 14; }\n"})
    run(wind, root, "build", env=env)
    subprocess.run([app], check=True)
    # A clean build with the list, and one after an error of the user's own.
    shutil.rmtree(os.path.join(root, "out"))
    run(wind, root, "build", env=env)
    subprocess.run([app], check=True)
    write(root, {"app/main.cpp": "int missing();\nint main() { return missing(); }\n"})
    out = run(wind, root, "build", env=env, expect=1)
    check("missing()" in out, out)
    print("share_functions: ok")


def test_pgo(wind, work):
    """pgo -- <command>: functions that the command did not run are compiled
    without optimization, the others with the profile."""
    env = dict(os.environ, WINDHOVER_TOOLCHAIN="clang")
    root = os.path.join(work, "pgo")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "pgo"
            [target.app]
            type = "executable"
            sources = ["*.cpp"]
        """,
        "main.cpp": "int hot(int); int cold(int);\n"
                    "int main(int n, char**) { int x = 0; for (int i = 0; i < 100000; ++i) x += hot(i); return n > 5 ? cold(x) : 0; }\n",
        "work.cpp": "int hot(int n) { return n * 3; }\nint cold(int n) { int unused = n; return unused * 5; }\n",
    })
    app = os.path.join(root, "out/release/bin/app" + (".exe" if WINDOWS else ""))
    clang = shutil.which("clang++") or os.path.join(os.environ.get("WINDHOVER_CLANG_DIR", "/nonexistent"), "bin", "clang++")
    probe = os.path.join(root, "probe")
    if WINDOWS or not os.path.exists(clang) or subprocess.run([clang, "-fprofile-generate", os.path.join(root, "work.cpp"),
                                                               os.path.join(root, "main.cpp"), "-o", probe], capture_output=True).returncode:
        print("pgo: skipped (needs Clang with its profile runtime)")
        return
    out = subprocess.run([wind, "pgo", "--", app], cwd=root, capture_output=True, text=True, env=env)
    out = out.stdout + out.stderr
    if "llvm-profdata was not found" in out:
        print("pgo: skipped (needs llvm-profdata)")
        return
    check("wrote profile.release.profdata" in out, out)
    subprocess.run([app], check=True)
    check("no work to do" in run(wind, root, "build", "-c", "release", env=env), "a build after pgo does work")
    with open(os.path.join(root, "out/release/build.ninja"), encoding="utf-8") as f:
        ninja = f.read()
    check("-fprofile-use=" in ninja and "-fprofile-generate" not in ninja, ninja)
    # Without its profile it is an ordinary build again.
    out = run(wind, root, "pgo", "--", sys.executable, "-c", "raise SystemExit(3)", env=env, expect=2)
    check("exit code 3" in out, out)
    os.remove(os.path.join(root, "profile.release.profdata"))
    run(wind, root, "build", "-c", "release", env=env)
    with open(os.path.join(root, "out/release/build.ninja"), encoding="utf-8") as f:
        check("-fprofile" not in f.read(), "the profile is still used")
    out = run(wind, root, "pgo", "-c", "debug", "--", app, env=env, expect=2)
    check("does not optimize" in out, out)
    print("pgo: ok")


def test_fast_codegen(wind, work):
    """codegen = "fast": TPDE where the compiler has it, the usual code elsewhere;
    a file it cannot compile falls back without a warning."""
    root = os.path.join(work, "fast-codegen")
    manifest = """
            format = 1
            [project]
            name = "fc"
            [target.app]
            type = "executable"
            sources = ["*.cpp"]
            [[target.app.when]]
            cfg = 'not(toolchain = "msvc")'
            compile_options = ["-Werror"]
            [configs.debug]
            debug_info = "none"
            codegen = "fast"
        """
    write(root, {
        "windhover.toml": manifest,
        "main.cpp": """
            #include <cmath>
            #include <cstdio>
            #include <initializer_list>
            #include <stdexcept>
            int plus_one(int);
            int main() {
                long double sum = 0;
                for (long double x : {0.75L, -3e300L, 0.0L}) {
                    int e = 0;
                    const long double m = std::frexp(x, &e);
                    if (std::isfinite(x) && std::ldexp(m, e) == x) sum += 1;
                }
                if (std::isfinite(HUGE_VALL) || std::isfinite(-HUGE_VALL) || std::isfinite(std::nanl(""))) return 2;
                try {
                    throw std::runtime_error("x");
                } catch (const std::exception&) {
                    sum += plus_one(0);
                }
                std::printf("%d\\n", static_cast<int>(sum));
                return sum == 4 ? 0 : 1;
            }
        """,
        "asm.cpp": """
            int plus_one(int n) {
            #if defined(__GNUC__) && defined(__x86_64__)
                __asm__("incl %0" : "+r"(n));
                return n;
            #else
                return n + 1;
            #endif
            }
        """,
    })
    run(wind, root, "build")
    app = os.path.join(root, "out/debug/bin/app" + (".exe" if WINDOWS else ""))
    subprocess.run([app], check=True)
    with open(os.path.join(root, "out/debug/build.ninja"), encoding="utf-8") as f:
        used = "-fpass-plugin=" in f.read()
    check(used == ("tpde-plugin.so" in run(wind, root, "doctor")), "the plugin is there but not used")
    check("no work to do" in run(wind, root, "build"), "the second build does work")
    write(root, {"windhover.toml": manifest.replace('debug_info = "none"', "")})
    check('codegen = "fast" is off' in run(wind, root, "build"), "no warning about debug_info")
    print("fast codegen: ok" + ("" if used else " (without TPDE)"))


def test_function_edits(wind, work):
    """function_edits = true: an edit inside a function compiles only that one, and the
    program is what a whole build makes; other compilers ignore the setting."""
    root = os.path.join(work, "function-edits")
    main = """
        #include <cstdio>
        #include <functional>
        #include <stdexcept>
        #include <string>
        #include <vector>
        static int counter = 10;
        static const std::string prefix = "p:";
        struct Shape {
            virtual ~Shape() = default;
            virtual int area() const { return 3; }
        };
        static int quiet(int x) { return x - 1; }
        std::string text(int x) {
            static int calls = 0;
            ++calls;
            return prefix + std::to_string(x + calls);
        }
        std::function<int(int)> adder(int k) {
            struct Pair { int a, b; };
            std::vector<Pair> pairs{{k, 1}, {k, 2}};
            return [pairs](int v) { return v + pairs.back().a + pairs.back().b; };
        }
        int guarded(int x) {
            try {
                return quiet(x) + static_cast<int>(text(x).size());
            } catch (const std::exception& e) {
                std::printf("caught %s\\n", e.what());
                return -1;
            }
        }
        int main() {
            Shape s;
            const Shape& r = s;
            std::printf("%s %s %d %d %d %d\\n", text(1).c_str(), text(2).c_str(), adder(3)(4), guarded(5), r.area(), counter);
            return 0;
        }
    """
    manifest = """
            format = 1
            [project]
            name = "fe"
            [target.app]
            type = "executable"
            sources = ["main.cpp"]
            [configs.debug]
            function_edits = {}
        """
    env = dict(os.environ, WINDHOVER_FUNCTION_EDITS="always")  # not only files that take long
    whole = os.path.join(work, "function-edits-whole")
    app = os.path.join(root, "out/debug/bin/app" + (".exe" if WINDOWS else ""))
    write(root, {"windhover.toml": manifest.format("true"), "main.cpp": main})
    run(wind, root, "build", env=env)
    used = "edit-plugin.so" in run(wind, root, "doctor", env=env)
    with open(os.path.join(root, "out/debug/build.ninja"), encoding="utf-8") as f:
        check(("__edit" in f.read()) == used, "the plugin is there but not used")
    edits = [  # and whether the function alone can be compiled
        ("++calls;", "calls += 2;\n\n", True),
        ("struct Pair { int a, b; };", "struct Pair { int a, b; std::string more = \"longer than any small string is\"; };", True),
        ("return 3;", "return counter++;", True),
        ("return prefix +", "if (x == 5) throw std::runtime_error(\"five\"); return prefix +", True),
        ("return x - 1;", "if (x == 5) throw std::runtime_error(\"quiet\"); return x - 1;", False),  # the caller has no handler for it
        ("return 0;", "return counter > 1000;", True),
        ("static int counter = 10;", "static int counter = 20;", False),
        ("struct Shape {", "struct Shape { int more = 1;", False),
    ]
    # The first compile after an edit keeps what the next ones start from.
    text = main + "\n"
    for before, after, possible in [("static int counter", "int first;\n        static int counter", False), *edits]:
        check(before in text, before)
        text = text.replace(before, after)
        for folder, setting in ((root, "true"), (whole, "false")):
            write(folder, {"windhover.toml": manifest.format(setting), "main.cpp": text})
            run(wind, folder, "build", env=env)
        out, want = (subprocess.run([app.replace(root, f)], capture_output=True, text=True, check=True).stdout for f in (root, whole))
        check(out == want, f"after {after!r}: {out!r} instead of {want!r}")
        alone = bool(glob.glob(os.path.join(root, "out/debug/obj/app/*.o.patch")))
        check(alone == (used and possible), f"{after!r}: {'only the function' if alone else 'the whole file'} was compiled")
    print("function edits: ok" + ("" if used else " (without the plugin)"))


def test_cacheable_generate(wind, work):
    """[[generate]] cacheable = true with the own cache: a clean rebuild takes
    the generated file from the cache instead of running the generator."""
    root = os.path.join(work, "gen_cache")
    python = sys.executable.replace("\\", "/")
    env = dict(os.environ, WINDHOVER_CACHE_DIR=os.path.join(work, "gen_cache_store"))
    def go(*args):
        p = subprocess.run([wind, *args], cwd=root, capture_output=True, text=True, env=env)
        check(p.returncode == 0, f"wind {' '.join(args)}:\n{p.stdout}{p.stderr}")
        return p.stdout + p.stderr
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "gencache"
            [cache]
            backend = "windhover"
            [tools.python]
            find = ["{os.path.basename(python)}"]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            [[target.app.generate]]
            name = "version"
            tool = "python"
            args = ["${{in:gen.py}}", "${{in:VERSION}}", "${{out:version.h}}"]
            outputs = ["version.h"]
            cacheable = true
        """,
        "VERSION": "1.0\n",
        "gen.py": """
            import sys
            open("runs.txt", "a").write("run\\n")
            v = open(sys.argv[1]).read().strip()
            open(sys.argv[2], "w").write('#pragma once\\n#define V "' + v + '"\\n')
        """,
        "src/main.cpp": '#include <cstdio>\n#include "version.h"\nint main() { std::puts(V); }\n',
    })
    runs = lambda: open(os.path.join(root, "runs.txt")).read().count("run")
    time.sleep(0.2)
    out = go("build")
    check(runs() == 1, "the generator did not run once")
    # A compile that includes the freshly generated header is stored too.
    # MSVC Debug links write an .ilk and are not cached (Doc 7 §7.1).
    check(f"cache: 0 hits, {2 if WINDOWS and 'with lld-link' not in out else 3} stored" in out, out)
    shutil.rmtree(os.path.join(root, "out"))
    out = go("build")
    check(runs() == 1, f"a clean rebuild ran the cacheable generator again:\n{out}")
    check(program(root, "debug", "app") == "1.0", "app after a cache hit")
    time.sleep(0.05)
    write(root, {"VERSION": "2.0\n"})
    go("build")
    check(runs() == 2 and program(root, "debug", "app") == "2.0", "a changed input did not rerun the generator")
    time.sleep(0.05)
    write(root, {"VERSION": "1.0\n"})
    go("build")
    check(runs() == 2 and program(root, "debug", "app") == "1.0", "the earlier result was not restored from the cache")
    out = go("explain", "--cache")
    check("cached (all declared inputs)" in out, out)


def test_cache_quarantine(wind, work):
    """The sampling verifier (Doc 7 §7.5): a cached output that differs from a
    fresh run turns caching off for that kind of step, keeps both copies for
    a bug report, and `cache clear` turns it back on."""
    root = os.path.join(work, "quarantine")
    python = sys.executable.replace("\\", "/")
    env = dict(os.environ, WINDHOVER_CACHE_DIR=os.path.join(work, "quarantine_store"))
    def go(*args, verify=None):
        e = dict(env)
        if verify is not None:
            e["WINDHOVER_CACHE_VERIFY"] = verify
        p = subprocess.run([wind, *args], cwd=root, capture_output=True, text=True, env=e)
        check(p.returncode == 0, f"wind {' '.join(args)}:\n{p.stdout}{p.stderr}")
        return p.stdout + p.stderr
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "quarantine"
            [cache]
            backend = "windhover"
            [tools.python]
            find = ["{os.path.basename(python)}"]
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
            [[target.app.generate]]
            name = "stamp"
            tool = "python"
            args = ["${{in:gen.py}}", "${{out:stamp.h}}"]
            outputs = ["stamp.h"]
            cacheable = true
        """,
        # Not reproducible: what the key cannot see changes the output.
        "gen.py": """
            import os, sys
            open(sys.argv[1], "w").write("#pragma once\\n#define STAMP 0x" + os.urandom(4).hex() + "\\n")
        """,
        "src/main.cpp": '#include "stamp.h"\nint main() { return STAMP == 0 ? 1 : 0; }\n',
    })
    time.sleep(0.2)
    go("build", verify="0")
    shutil.rmtree(os.path.join(root, "out"))
    out = go("build", verify="1")
    check("verification mismatch for" in out and "-> .h" in out and "VERIFICATION MISMATCH" in out, out)
    stats = go("cache")
    check("Not cached after a verification mismatch" in stats and "-> .h" in stats and "stamp.h" in stats, stats)
    copies = stats.split("copies: ")[1].splitlines()[0].strip()
    check(sorted(os.listdir(copies)) == ["cached-stamp.h", "fresh-stamp.h", "what"], str(os.listdir(copies)))
    # Quarantined: the generator runs on every clean build, compiles still hit.
    shutil.rmtree(os.path.join(root, "out"))
    out = go("build", verify="0")
    check("1 not cached after a verification mismatch" in out and "GEN" in out, out)
    go("cache", "clear")
    shutil.rmtree(os.path.join(root, "out"))
    out = go("build", verify="0")
    check("not cached after" not in out and "stored" in out, out)
    print("ok: cache verification quarantine")


def test_undeclared_generated_input(wind, work):
    """E2101 (Doc 5 §5.4): a compile that reads a build-folder file it does not
    wait for fails the build, every time, until the manifest is fixed."""
    root = os.path.join(work, "e2101")
    python = sys.executable.replace("\\", "/")
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "e2101"
            [tools.python]
            find = ["{os.path.basename(python)}"]
            [target.core]
            type = "static"
            sources = ["src/*.cpp"]
            [[target.core.generate]]
            name = "hdr"
            tool = "python"
            args = ["${{in:gen.py}}", "${{out:a.h}}"]
            outputs = ["a.h"]
            [target.user]
            type = "static"
            sources = ["u/*.cpp"]
            includes = ["out/debug/gen/core"]
        """,
        "gen.py": """
            import os, sys
            open(sys.argv[1], "w").write("#pragma once\\n#define A 1\\n")
            gen = os.path.dirname(os.path.dirname(sys.argv[1]))
            open(os.path.join(gen, "side.h"), "w").write("#pragma once\\n#define SIDE 2\\n")
        """,
        "src/c.cpp": '#include "a.h"\nint c() { return A; }\n',
        "u/u.cpp": "int u() { return 0; }\n",
    })
    time.sleep(0.2)
    run(wind, root, "build")
    # core now reads the generator's side output, and user reads core's
    # generated header without depending on core.
    time.sleep(0.05)
    write(root, {"src/c.cpp": '#include "a.h"\n#include "side.h"\nint c() { return A + SIDE; }\n',
                 "u/u.cpp": '#include "a.h"\nint u() { return A; }\n'})
    out = run(wind, root, "build", expect=1)
    check("E2101" in out and "read out/debug/gen/core/side.h" in out and "no step declares it" in out, out)
    check("read out/debug/gen/core/a.h" in out and "not ordered after" in out, out)
    out = run(wind, root, "build", expect=1)
    check(out.count("error[E2101]") == 2, f"the error did not persist:\n{out}")


def test_pch_apply(wind, work):
    root = os.path.join(work, "pch-apply")
    files = {"windhover.toml": """
        format = 1
        [project]
        name = "pa"

        [target.lib]   # the library
        type = "static"
        sources = ["lib/src/*.cpp"]
        public.includes = ["lib/include"]
    """, "lib/include/lib/own.h": "#pragma once\nint own();\n"}
    for i in range(4):
        files[f"lib/src/f{i}.cpp"] = ("#include <vector>\n#include <string>\n#include <lib/own.h>\n"
                                      f"int f{i}() {{ std::vector<std::string> v{{\"a\"}}; return (int)v.size(); }}\n")
    write(root, files)
    run(wind, root, "build")
    out = run(wind, root, "pch", "lib")
    check("#include <vector>" in out and "own.h" not in out and "--apply" in out, f"pch lib:\n{out}")
    out = run(wind, root, "pch", "lib", "--apply")
    check('set pch = "lib/src/pch.h" in [target.lib] (windhover.toml:6)' in out, f"pch --apply:\n{out}")
    with open(os.path.join(root, "lib", "src", "pch.h"), encoding="utf-8") as f:
        header = f.read()
    check("#include <string>\n#include <vector>\n" in header and "own.h" not in header, f"pch.h:\n{header}")
    out = run(wind, root, "build")
    check("PCH lib/src/pch.h" in out, f"build after --apply:\n{out}")
    out = run(wind, root, "pch", "lib", "--apply")
    check("already sets pch" in out, f"second --apply:\n{out}")
    run(wind, root, "pch", expect=2)
    print("ok: pch --apply")


def test_noop_fast_path(wind, work):
    """Doc 19 P4a: Ninja is skipped only when the last build provably made
    the requested outputs and nothing changed since."""
    root = os.path.join(work, "noop")
    shutil.rmtree(root, ignore_errors=True)
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "noop"
            [target.lib]
            type = "static"
            sources = ["lib.cpp"]
            [target.app]
            type = "executable"
            sources = ["main.cpp"]
            deps = ["lib"]
        """,
        "lib.cpp": "int lib_value() { return 1; }\n",
        "main.cpp": "#include <cstdio>\nint lib_value();\nint main() { std::printf(\"%d\\n\", lib_value()); }\n",
    })
    run(wind, root, "build")
    out = run(wind, root, "build")
    check("no work to do" in out and "ninja" not in out, f"no-op build ran Ninja:\n{out}")
    # A partial build after an edit does not prove the other targets up to date.
    # (link.exe /INCREMENTAL compares library members by 1-second time stamps,
    # so an edit within the same second as the last build can go unnoticed.)
    time.sleep(1.1 if WINDOWS else 0.05)
    write(root, {"lib.cpp": "int lib_value() { return 2; }\n"})
    run(wind, root, "build", "lib")
    out = run(wind, root, "build")
    got = program(root, "debug", "app")
    check("LINK" in out and got == "2", f"full build after a partial one (app printed {got!r}):\n{out}")
    # An output deleted by hand is rebuilt.
    os.remove(os.path.join(root, "out", "debug", "bin", "app" + EXE))
    out = run(wind, root, "build")
    check("LINK" in out and program(root, "debug", "app") == "2", f"deleted output not rebuilt:\n{out}")

    # The recorded inputs: a header that shadows an included one is found with
    # the shadow record intact, deleted or damaged, and a lost or damaged
    # signature file costs one Ninja run, not the fast path.
    write(root, {
        "inc/value.h": "#define VALUE 5\n",
        "main.cpp": "#include <cstdio>\n#include \"value.h\"\nint main() { std::printf(\"%d\\n\", VALUE); }\n",
    })
    manifest = os.path.join(root, "windhover.toml")
    with open(manifest, encoding="utf-8") as f:
        text = f.read()
    write(root, {"windhover.toml": text + 'includes = ["inc"]\n'})
    record = {n: os.path.join(root, "out", "debug", n) for n in ("inputs.sig", "shadows.sig")}
    for damage in ("none", "delete", "truncate"):
        run(wind, root, "build")
        check(program(root, "debug", "app") == "5", f"shadow record ({damage}): before")
        if damage == "delete":
            os.remove(record["shadows.sig"])
        elif damage == "truncate":
            with open(record["shadows.sig"], "r+b") as f:
                f.truncate(os.path.getsize(record["shadows.sig"]) // 2)
        out = run(wind, root, "build")
        check("no work to do" in out and "ninja" not in out, f"shadow record ({damage}): no-op build ran Ninja:\n{out}")
        time.sleep(0.05)
        write(root, {"value.h": "#define VALUE 6\n"})
        out = run(wind, root, "build")
        check(program(root, "debug", "app") == "6", f"shadow record ({damage}): shadowing header missed:\n{out}")
        os.remove(os.path.join(root, "value.h"))
    run(wind, root, "build")
    for damage in ("delete", "truncate"):
        if damage == "delete":
            os.remove(record["inputs.sig"])
        else:
            with open(record["inputs.sig"], "r+b") as f:
                f.truncate(os.path.getsize(record["inputs.sig"]) - 10)
        run(wind, root, "build")
        out = run(wind, root, "--log=debug", "build")
        check("up-to-date check" in out and "time: ninja" not in out, f"signatures ({damage}): not on the fast path again:\n{out}")
    print("ok: no-op fast path")


def test_nested_include_dirs(wind, work):
    """A new header shadows one found through a folder inside another searched
    folder: rebuilt, and not from the old cached object."""
    root = os.path.join(work, "nested")
    shutil.rmtree(root, ignore_errors=True)
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "nested"
            [cache]
            backend = "windhover"
            [target.app]
            type = "executable"
            sources = ["src/main.cpp"]
            includes = ["a", "a/inc"]
        """,
        "a/inc/value.h": "#define VALUE 5\n",
        "src/main.cpp": "#include <cstdio>\n#include \"value.h\"\nint main() { std::printf(\"%d\\n\", VALUE); }\n",
    })
    env = dict(os.environ, WINDHOVER_CACHE_DIR=os.path.join(work, "nested-cache"))
    pause = 1.1 if WINDOWS else 0.2  # the cache does not store inputs written just before the compile
    time.sleep(pause)
    run(wind, root, "build", env=env)
    check(program(root, "debug", "app") == "5", "nested include folders: first build")
    time.sleep(pause)
    write(root, {"a/value.h": "#define VALUE 6\n"})
    time.sleep(pause)
    out = run(wind, root, "build", env=env)
    check(program(root, "debug", "app") == "6", f"nested include folders: shadowing header missed:\n{out}")
    os.remove(os.path.join(root, "a", "value.h"))
    time.sleep(pause)
    out = run(wind, root, "build", env=env)
    check(program(root, "debug", "app") == "5" and "0 hits" not in out, f"nested include folders: first result not reused:\n{out}")
    print("ok: nested include folders")


def test_thin_archive(wind, work):
    """Linux: Ninja writes thin archives itself, byte for byte as ar does, and
    leaves GCC's split debug information in the object."""
    if not sys.platform.startswith("linux") or not shutil.which("g++") or not shutil.which("gcc-ar"):
        return
    root = os.path.join(work, "thin")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "thin"
            [target.util]
            type = "static"
            sources = ["util/**/*.cpp"]
            [target.app]
            type = "executable"
            sources = ["main.cpp"]
            deps = ["util"]
        """,
        # Weak, unique, common-looking and local symbols; an object without any.
        "util/a.cpp": "template <class T> struct S { static inline T v = 1; };\nint b();\nstatic int l() { return 2; }\n"
                      "int zero;\nint a() { return S<int>::v + l() + b() + zero; }\n",
        "util/deep/b.cpp": "inline int w() { static int n = 3; return n; }\nint b() { return w(); }\n",
        "util/empty.cpp": "static_assert(true);\n",
        "main.cpp": "#include <cstdio>\nint a();\nint main() { std::printf(\"%d\\n\", a()); }\n",
    })
    env = dict(os.environ, WINDHOVER_TOOLCHAIN="gcc")
    archive = os.path.join(root, "out", "debug", "lib", "libutil.a")
    for value, edit in (("6", None), ("7", "inline int w() { static int n = 4; return n; }\nint b() { return w(); }\nint c() { return 0; }\n")):
        if edit:
            write(root, {"util/deep/b.cpp": edit})
        run(wind, root, "build", env=env)
        check(program(root, "debug", "app") == value, "thin archive: wrong program")
        with open(archive, "rb") as f:
            ours = f.read()
        members = subprocess.run(["ar", "t", archive], cwd=root, capture_output=True, text=True, check=True).stdout.split()
        check(len(members) == 3, f"thin archive: members {members}")
        os.remove(archive)
        subprocess.run(["gcc-ar", "qcsDT", archive[len(root) + 1:], *(os.path.relpath(os.path.join(root, m), root) for m in members)],
                       cwd=root, check=True)
        with open(archive, "rb") as f:
            check(f.read() == ours, "thin archive: not what ar writes")
        for m in members:
            check(os.path.samefile(os.path.join(root, m), os.path.join(root, m[:-2] + ".dwo")), f"{m}: its .dwo is another file")
    print("ok: thin archives and split debug information")


def library(data):
    """The members of a Windows static library (name, date, content) and which one its index gives for each symbol."""
    members, index, long_names, at = {}, {}, b"", 8
    check(data[:8] == b"!<arch>\n", "not a library")
    while at < len(data):
        name, date, size = data[at:at + 16].rstrip(), data[at + 16:at + 28].strip(), int(data[at + 48:at + 58])
        content = data[at + 60:at + 60 + size]
        if name == b"/" and not index:
            n = int.from_bytes(content[:4], "big")
            for i, symbol in enumerate(content[4 + 4 * n:].split(b"\0")[:n]):
                index.setdefault(symbol, int.from_bytes(content[4 + 4 * i:8 + 4 * i], "big"))
        elif name == b"//":
            long_names = content
        elif name != b"/" and not name.startswith(b"/<"):  # /<...>/: tables of newer tools
            if name.startswith(b"/"):
                start = int(name[1:])
                name = long_names[start:long_names.index(b"\0", start)]
            members[at] = (name.rstrip(b"/").replace(b"\\", b"/"), date, content)  # lib.exe turns the slashes
        at += 60 + size + size % 2
    return [*members.values()], {symbol: members[offset][0] for symbol, offset in index.items()}


def test_coff_library(wind, work):
    """Windows: Ninja writes static libraries itself, as lib.exe does."""
    if not WINDOWS:
        return
    root = os.path.join(work, "coff-library")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "cofflib"
            [target.util]
            type = "static"
            sources = ["util/*.cpp"]
            [target.app]
            type = "executable"
            sources = ["main.cpp"]
            deps = ["util"]
        """,
        "util/shared.h": "#pragma once\ntemplate <class T> struct S { virtual ~S() {} static inline T v = 1; };\n"
                         "struct D : S<int> {};\ninline int twice(int x) { static int n = 2; return x * n; }\n",
        "util/a.cpp": '#include "shared.h"\nint b();\nint zero;\nextern "C" __declspec(selectany) int any = 0;\n'
                      "D* make() { return new D[2]; }\nvoid drop(D* d) { delete[] d; }\n"
                      "int a() { return S<int>::v + twice(b()) + zero; }\n",
        "util/b.cpp": '#include "shared.h"\n#include <stdexcept>\nint b() { D d; if (twice(1) != 2) throw std::runtime_error("b"); return d.v; }\n',
        "util/c.cpp": "static_assert(true);\n",
        "main.cpp": "#include <cstdio>\nint a();\nint main() { std::printf(\"%d\\n\", a()); }\n",
    })
    run(wind, root, "build")
    check(program(root, "debug", "app") == "3", "library: wrong program")
    with open(os.path.join(root, "out", "debug", "build.ninja"), encoding="utf-8") as f:
        edge = next(e for e in f.read().split("\nbuild ") if e.startswith("out/debug/lib/util.lib:"))
    check("coff_library = 1" in edge, f"library: {edge}")
    objects = re.search(r": archive (.*)", edge)[1].split()
    tool = re.search(r'  cmd = (?:"([^"]+)"|(\S+)) ', edge.replace("$ ", " ").replace("$:", ":"))
    subprocess.run([tool[1] or tool[2], "/nologo", "/OUT:theirs.lib", *objects], cwd=root, check=True)
    found = []
    for name in ("theirs.lib", os.path.join("out", "debug", "lib", "util.lib")):
        with open(os.path.join(root, name), "rb") as f:
            found.append(library(f.read()))
    (their_members, their_index), (members, index) = found
    msvc = os.path.basename(tool[1] or tool[2]).lower() == "lib.exe"  # llvm-lib leaves the dates out
    check([m if msvc else (m[0], m[2]) for m in their_members] == [m if msvc else (m[0], m[2]) for m in members],
          f"library: members {[m[:2] for m in members]}, not {[m[:2] for m in their_members]}")
    check(index == their_index, f"library: index differs: {set(index.items()) ^ set(their_index.items())}")
    print("ok: static libraries without lib.exe")


def test_watch(wind, work):
    """`wind watch` (Doc 19 P11): builds, then rebuilds after a save."""
    root = os.path.join(work, "watch")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "watch"
            [target.app]
            type = "executable"
            sources = ["src/*.cpp"]
        """,
        "src/main.cpp": "int main() { return 3; }\n",
    })
    import queue
    import threading
    p = subprocess.Popen([wind, "watch"], cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    lines = queue.Queue()
    threading.Thread(target=lambda: [lines.put(l) for l in p.stdout], daemon=True).start()

    def wait_for(text, timeout=60):
        seen = []
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = lines.get(timeout=1)
            except queue.Empty:
                continue
            seen.append(line)
            if text in line:
                return seen
        raise Failure(f"watch: no '{text}' in:\n{''.join(seen)}")

    try:
        wait_for("watching for changes")
        check(program_rc(root, "debug", "app") == 3, "watch: first build")
        time.sleep(0.3)
        write(root, {"src/main.cpp": "int main() { return 4; }\n"})
        out = "".join(wait_for("watching for changes"))
        check("CXX src/main.cpp" in out and program_rc(root, "debug", "app") == 4, f"watch: rebuild:\n{out}")
    finally:
        p.kill()
        p.wait()
    print("ok: watch")


def program_rc(root, config, name):
    exe = os.path.join(root, "out", config, "bin", name + (".exe" if WINDOWS else ""))
    return subprocess.run([exe]).returncode


def test_configure(wind, work):
    """[[configure]] with checks, for_each with runtime_dir, generate steps in [[when]]."""
    root = os.path.join(work, "configure")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "configure"
            [target.upper]
            type = "executable"
            host_tool = true
            sources = ["tools/upper.cpp"]
            [target.app]
            type = "executable"
            sources = ["app/main.cpp"]
            [[target.app.configure]]
            template = "app/config.h.in"
            output = "config.h"
            defines = ['APP_NAME="cfg"', "OPT_OFF=OFF"]
            check_headers = ["stdio.h", "no/such_header.h"]
            check_functions = ["malloc", "windhover_no_such_function", "free"]
            [[target.app.generate]]
            name = "data"
            for_each = ["data/*.txt"]
            tool = "upper"
            args = ["${item}", "${out:${stem}.up}"]
            outputs = ["${stem}.up"]
            runtime_dir = "data"
            [[target.app.when]]
            cfg = 'config = "debug"'
            [[target.app.when.configure]]
            template = "app/config.h.in"
            output = "debug_only.h"
        """,
        "app/config.h.in": """
            #cmakedefine APP_NAME @APP_NAME@
            #cmakedefine OPT_OFF
            #cmakedefine01 HAVE_STDIO_H
            #cmakedefine01 HAVE_NO_SUCH_HEADER_H
            #cmakedefine01 HAVE_MALLOC
            #cmakedefine01 HAVE_FREE
            #cmakedefine01 HAVE_WINDHOVER_NO_SUCH_FUNCTION
        """,
        "app/main.cpp": """
            #include "config.h"
            #include <cstdio>
            #if defined(OPT_OFF)
            #error OPT_OFF is false
            #endif
            #if __has_include("debug_only.h")
            #define MODE "debug"
            #else
            #define MODE "other"
            #endif
            int main() {
                std::printf("%s %d%d%d%d%d %s\\n", APP_NAME, HAVE_STDIO_H, HAVE_NO_SUCH_HEADER_H, HAVE_MALLOC, HAVE_FREE,
                            HAVE_WINDHOVER_NO_SUCH_FUNCTION, MODE);
            }
        """,
        "tools/upper.cpp": """
            #include <cctype>
            #include <fstream>
            int main(int, char** argv) {
                std::ifstream in(argv[1]);
                std::ofstream out(argv[2]);
                for (char c; in.get(c);) out.put(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            }
        """,
        "data/one.txt": "one\n",
    })
    def copied(name):
        with open(os.path.join(root, "out", "debug", "bin", "data", name), encoding="utf-8") as f:
            return f.read()

    run(wind, root, "build")
    check(program(root, "debug", "app") == "cfg 10110 debug", f"configure: {program(root, 'debug', 'app')}")
    check(copied("one.up") == "ONE\n", "for_each: output next to the program")
    check(steps_of(run(wind, root, "build")) == [], "configure: second build is not a no-op")
    # A new matching file is a new step; a changed one updates its copy only.
    write(root, {"data/two.txt": "two\n"})
    steps = steps_of(run(wind, root, "build"))
    check(steps == ["GEN app/data:two.txt", "COPY out/debug/bin/data/two.up"], f"for_each: new file ran {steps}")
    write(root, {"data/one.txt": "1st\n"})
    steps = steps_of(run(wind, root, "build", "app"))
    check(steps == ["GEN app/data:one.txt", "COPY out/debug/bin/data/one.up"], f"for_each: changed file ran {steps}")
    check(copied("one.up") == "1ST\n", "for_each: the copy follows its source")
    run(wind, root, "build", "-c", "release")
    check(program(root, "release", "app") == "cfg 10110 other", "configure: [[when]] steps apply per configuration")
    print("ok: [[configure]], for_each and runtime_dir")


def test_prebuilt(wind, work):
    root = os.path.join(work, "prebuilt")
    sdk = os.path.join(root, "sdk")

    def build_sdk(number):
        write(sdk, {
            "windhover.toml": """
                format = 1
                [project]
                name = "sdk"
                [target.sdk]
                type = "static"
                sources = ["sdk.cpp"]
            """,
            "sdk.cpp": f"int sdkNumber() {{ return {number}; }}\n",
        })
        run(wind, sdk, "build")
        run(wind, sdk, "build", "-c", "release")

    build_sdk(1)
    lib = "sdk.lib" if WINDOWS else "libsdk.a"
    write(root, {
        "windhover.toml": f"""
            format = 1
            [project]
            name = "prebuilt"
            [dependencies.sdk]
            prebuilt = {{ includes = ["include"], defines = ["SDK=7"], libs = {{ debug = ["sdk/out/debug/lib/{lib}"], release = ["sdk/out/release/lib/{lib}"] }} }}
            [target.app]
            type = "executable"
            sources = ["main.cpp"]
            packages = ["sdk"]
        """,
        "include/sdk.h": "int sdkNumber();\n",
        "main.cpp": """
            #include <cstdio>
            #include <sdk.h>
            int main() { std::printf("%d %d", sdkNumber(), SDK); }
        """,
        # The user's own, which Windhover neither reads nor complains about.
        "vcpkg.json": "{}\n",
    })
    # A vcpkg that would fail if anything looked for it.
    env = {**os.environ, "VCPKG_ROOT": os.path.join(root, "no-vcpkg")}
    run(wind, root, "build", env=env)
    run(wind, root, "build", "-c", "release", env=env)
    check(program(root, "debug", "app") == "1 7" and program(root, "release", "app") == "1 7", "prebuilt: wrong output")
    out = run(wind, root, "deps", env=env)
    check("via prebuilt" in out and "sdk/out/debug/lib/" + lib in out.replace("\\", "/"), f"prebuilt: deps shows\n{out}")
    check("no work to do" in run(wind, root, "build", env=env), "prebuilt: second build is not a no-op")
    build_sdk(2)
    run(wind, root, "build", env=env)
    check(program(root, "debug", "app") == "2 7", "prebuilt: a changed library did not relink the program")
    print("ok: prebuilt dependencies")


def test_pkg_config(wind, work):
    if not (shutil.which("pkg-config") or shutil.which("pkgconf")):
        print("skipped: pkg-config dependencies (no pkg-config)")
        return
    root = os.path.join(work, "pkgconfig")
    write(root, {
        "windhover.toml": """
            format = 1
            [project]
            name = "pc"
            [dependencies]
            greet = { pkg_config = ["greet"] }
            elsewhere = { pkg_config = ["no-such-module"], platform = "all(windows, linux)" }
            elsewhere-vcpkg = { platform = "all(windows, linux)" }
            [target.app]
            type = "executable"
            sources = ["main.cpp"]
            packages = ["greet"]
            [[target.app.when]]
            cfg = "all(windows, linux)"
            packages = ["elsewhere", "elsewhere-vcpkg"]
        """,
        "main.cpp": """
            #include <cstdio>
            #include <greet.h>
            int main() { std::puts(GREETING GREET_NAME); }
        """,
        "system/include/greet.h": '#define GREETING "hello "\n',
        "pc/greet.pc": """
            Name: greet
            Description: test
            Version: 1
            Cflags: -I${pcfiledir}/../system/include -DGREET_NAME=__FILE_NAME_FALLBACK
        """.replace("__FILE_NAME_FALLBACK", "GREETING"),
    })
    env = {**os.environ, "PKG_CONFIG_PATH": os.path.join(root, "pc")}
    # Strawberry Perl's pkg-config.BAT fails on every call when started from Git Bash.
    tool = shutil.which("pkg-config") or shutil.which("pkgconf")
    p = subprocess.run([tool, "--cflags", "greet"], env=env, capture_output=True, text=True)
    if "-DGREET_NAME" not in p.stdout:
        print(f"skipped: pkg-config dependencies ({tool} does not work: {p.stderr.strip()})")
        return
    run(wind, root, "build", env=env)
    check(program(root, "debug", "app") == "hello hello", "pkg_config: wrong output")
    check("no work to do" in run(wind, root, "build", env=env), "pkg_config: second build is not a no-op")
    out = run(wind, root, "build", expect=2, env={**os.environ, "PKG_CONFIG_PATH": ""})
    check("E3115" in out, f"pkg_config: missing module gave\n{out}")
    print("ok: pkg_config dependencies")


def test_start(wind, work):
    root = os.path.join(work, "start")
    os.makedirs(root)
    check("wind new" in run(wind, root, "-C", ".", "build", expect=2), "an empty folder should lead to `wind new`")
    run(wind, root, "new", "My App")
    app = os.path.join(root, "My App")
    check("Hello from my-app!" in run(wind, app, "run"), "the first program did not run")
    check("already" in run(wind, app, "new", expect=2), "`wind new` replaced a project")
    # Sources that are there stay as they are; the program's arguments and exit code pass through.
    write(root, {"old/src/deep/main.cc": "int main(int argc, char**) { return argc; }"})
    old = os.path.join(root, "old")
    run(wind, old, "new")
    check(not os.path.exists(os.path.join(old, "src", "main.cpp")), "`wind new` added a program to existing sources")
    run(wind, old, "run", "--", "-c", "b", expect=3)
    # Several programs: one has to be named, and a library is none.
    write(root, {"many/windhover.build": """
        lib = static_library("lib", "lib.cpp")
        for n in ["one", "two"] { executable(n, "${n}.cpp", deps = lib) }
        """, "many/lib.cpp": "int f() { return 5; }", "many/one.cpp": "int f(); int main() { return f(); }",
        "many/two.cpp": "int f(); int main() { return f() + 1; }"})
    many = os.path.join(root, "many")
    check("one, two" in run(wind, many, "run", expect=2), "`wind run` should name the programs")
    run(wind, many, "run", "two", expect=6)
    check("library" in run(wind, many, "run", "lib", expect=2), "`wind run` took a library")
    # Help is short, and about what was asked.
    check("did you mean 'wind build'" in run(wind, root, "bild", expect=2), "no suggestion for a command")
    out = run(wind, root, "build", "--jbos", "3", expect=2)
    check("did you mean '--jobs'" in out and len(out.splitlines()) < 8, f"an unknown option:\n{out}")
    check("--junit" in run(wind, root, "test", "--help") and "--junit" not in run(wind, root, "help", "build"), "the help of one command")
    everything = run(wind, root, "help", "all")
    for command in re.findall(r"^  ([a-z]+)\b.*", everything[everything.index("commands:"):everything.index("global options:")], re.M):
        check(f"  {command}" in run(wind, root, "help", command), f"`wind help {command}`")
    print("ok: wind new, wind run and the help")


def test_script(wind, work):
    root = os.path.join(work, "script")
    example = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "examples", "script")
    shutil.copytree(example, root, ignore=shutil.ignore_patterns("out", ".windhover", "compile_commands.json"))
    run(wind, root, "build")
    text = program(root, "debug", "shapes")
    check(text == "hello from shapes 1.4.0: area 12, in color", f"unexpected output: {text}")
    out = run(wind, root, "build")
    check("no work to do" in out, f"an unchanged script was planned or built again:\n{out}")
    # One script, every configuration.
    run(wind, root, "build", "-c", "release")
    check(program(root, "release", "shapes").endswith("in color, for release"), "the release-only define is missing")

    # Options stay set, and go back with an empty value.
    run(wind, root, "build", "-D", "color=off", "-Dgreeting=welcome")
    check(program(root, "debug", "shapes") == "welcome from shapes 1.4.0: area 12", "-D did not reach the script")
    out = run(wind, root, "build")
    check("no work to do" in out, f"the options were not kept:\n{out}")
    out = run(wind, root, "options")
    check("color=false  (default: true)" in out and "greeting=welcome" in out and "[hello, welcome]" in out, f"options:\n{out}")
    run(wind, root, "-D", "color=", "build")
    check("in color" in program(root, "debug", "shapes"), "-D color= did not go back to the default")
    check("E0907" in run(wind, root, "build", "-D", "colour=on", expect=2), "an unknown option was accepted")
    check("E0907" in run(wind, root, "build", "-D", "greeting=bye", expect=2), "an invalid choice was accepted")
    check("greeting=welcome" in run(wind, root, "options"), "a refused option was saved")

    # glob(): a new file is a new test, without a word to Windhover.
    out = run(wind, root, "test")
    check("2 passed" in out, f"tests:\n{out}")
    write(root, {"tests/third_test.cpp": "int main() { return 0; }\n"})
    out = run(wind, root, "test")
    check("3 passed" in out and "third_test" in out, f"the new test file was not found:\n{out}")

    # Everything a script looks at counts: files, environment variables, programs.
    with open(os.path.join(root, "windhover.build"), "a", encoding="utf-8") as f:
        f.write('print("configuring")\n'
                'let tool = run(["%s", "-c", "print(open(\'tool.txt\').read())"])\n' % sys.executable.replace("\\", "/") +
                'executable("info", sources = ["info.cpp"]) {\n'
                '    defines = ["INFO=\\"${trim(read("info.txt"))} ${env("SCRIPT_TEST", "unset")} ${tool}\\""]\n}\n')
    write(root, {"info.cpp": "#include <cstdio>\nint main() { std::puts(INFO); }\n", "info.txt": "one\n", "tool.txt": "t1"})
    env = {k: v for k, v in os.environ.items() if k != "SCRIPT_TEST"}
    out = run(wind, root, "build", env=env)
    check(out.count("configuring") == 1, f"print() should show once:\n{out}")
    check(program(root, "debug", "info") == "one unset t1", program(root, "debug", "info"))
    write(root, {"info.txt": "two\n", "tool.txt": "t2"})
    run(wind, root, "build", env={**env, "SCRIPT_TEST": "set"})
    check(program(root, "debug", "info") == "two set t2", program(root, "debug", "info"))
    check("no work to do" in run(wind, root, "build", env={**env, "SCRIPT_TEST": "set"}), "a stable script should cost nothing")

    # `os` and the like are the system built for, wherever its name comes from.
    system = 'project("p")\nexecutable("t", sources = ["${os}-${arch}-${android}-${linux}.cpp"])\n'
    write(root, {"system/windhover.build": system})
    want = "android-aarch64-true-false.cpp"
    check(want in run(wind, root + "/system", "show", "-p", "android", env=env), "--platform did not reach the script")
    check(want in run(wind, root + "/system", "show", env={**env, "WINDHOVER_PLATFORM": "android-arm64"}), "WINDHOVER_PLATFORM did not reach the script")
    write(root, {"system/windhover.build": system + 'toolchain.platform = "android"\nplatform.board = { target = "riscv64-linux-gnu" }\n'})
    check(want in run(wind, root + "/system", "show", env=env), "toolchain.platform did not reach the script")
    check("-false-" in run(wind, root + "/system", "show", "-p", "native", env=env), "-p native is not this machine")
    check("linux-riscv64-false-true.cpp" in run(wind, root + "/system", "show", "-p", "board", env=env), "the script's own platform did not reach it")

    # An error shows the line of the script, and `clean` still works.
    write(root, {"windhover.build": 'project("shapes")\nexecutable("shapes") { sources = [nme] }\n'})
    out = run(wind, root, "build", expect=2)
    check("error[E0902]: 'nme' has no value" in out and "windhover.build:2:" in out and "^^^" in out, f"error:\n{out}")
    run(wind, root, "clean")
    check(not os.path.exists(os.path.join(root, "out", "debug")), "clean left the outputs")


def test_old_names(wind, work):
    """Projects from when Windhover was called Kestrel or CMake+ still build."""
    for old in ("kestrel", "cmakeplus"):
        check_old_name(wind, work, old)
    print("ok: old names")


def check_old_name(wind, work, old):
    root = os.path.join(work, "old-names-" + old)
    app = "int lib(); int main() { return lib() - EXPECTED; }\n"
    write(root, {
        old + ".toml": f"""
            format = 1
            [project]
            name = "old"
            [toolchain]
            prefer = ["{old}-clang", "msvc", "gcc", "clang"]
            [cache]
            backend = "{old}"
            [workspace]
            members = ["app"]
            [target.lib]
            type = "static"
            sources = ["*.cpp"]
        """,
        "lib.cpp": "int lib() { return 7; }\n",
        f"app/{old}.build": 'project("app")\nlet answer = option("answer", 7, "what lib() returns")\n'
                          'executable("app", sources = ["*.cpp"], deps = ["lib"], defines = ["EXPECTED=${answer}"])\n',
        "app/app.cpp": app,
        f".{old}/options": "answer=5\n",
    })
    cache = os.path.join(work, f"old-names-cache-{old}")
    env = {k: v for k, v in os.environ.items() if k != "WINDHOVER_CACHE_DIR"} | {old.upper() + "_CACHE_DIR": cache}
    run(wind, os.path.join(root, "app"), "build", env=env)
    check(subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)]).returncode == 2, "the saved option was lost")
    check(os.path.isdir(cache), old.upper() + "_CACHE_DIR was not read")
    check(os.path.isdir(os.path.join(root, ".windhover")) and not os.path.exists(os.path.join(root, "." + old)), "the state folder was not renamed")
    # A new name goes first.
    write(root, {"app/windhover.build": 'project("app")\nexecutable("app", sources = ["*.cpp"], deps = ["lib"], defines = ["EXPECTED=6"])\n'})
    run(wind, root, "build", env=env)
    check(subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)]).returncode == 1, "windhover.build was not read")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wind", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--only", help="run one group, e.g. component")
    a = ap.parse_args()
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    # The sampling verifier rebuilds 1% of cache hits by default; tests that
    # count runs must not depend on it (test_own_cache and the quarantine
    # test turn it on themselves).
    os.environ["WINDHOVER_CACHE_VERIFY"] = "0"
    os.environ["WINDHOVER_CACHE_DIR"] = os.path.join(os.path.abspath(a.work), "cache")  # std PCHs go there in any project
    os.environ["WINDHOVER_BACKGROUND"] = "0"  # work folders are deleted right after a build
    # Run every group and report all failures: a Windows CI round takes over an hour.
    failed = []
    for test in [f for name, f in globals().items() if name.startswith("test_")]:
        if a.only and test.__name__ != "test_" + a.only:
            continue
        try:
            test(a.wind, a.work)
        except Failure as e:
            print(f"FAILED ({test.__name__}): {e}", file=sys.stderr)
            failed.append(test.__name__)
    if failed:
        raise Failure(f"{len(failed)} group(s) failed: {', '.join(failed)}")
    print("all feature checks passed")


if __name__ == "__main__":
    try:
        main()
    except Failure as e:
        print(f"FAILED: {e}", file=sys.stderr)
        sys.exit(1)
