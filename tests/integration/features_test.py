#!/usr/bin/env python3
"""End-to-end tests for M2 manifest features, on small generated projects.

  when   [[target.X.when]] blocks apply per configuration
  test   `cmakeplus test`: build + run, filters, timeouts, JUnit, exit codes
  ws     workspaces: members, cross-member deps, running inside a member
"""
import argparse
import os
import shutil
import subprocess
import sys
import textwrap
import xml.etree.ElementTree as ET

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""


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


def run(cmakeplus, root, *args, expect=0):
    p = subprocess.run([cmakeplus, *args], cwd=root, capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    out = p.stdout + p.stderr
    if p.returncode != expect:
        raise Failure(f"cmakeplus {' '.join(args)} exited {p.returncode}, expected {expect}:\n{out}")
    return out


def program(root, config, name):
    p = subprocess.run([os.path.join(root, "out", config, "bin", name + EXE)], capture_output=True, text=True)
    return p.stdout.strip()


def test_when(cmakeplus, work):
    root = os.path.join(work, "when")
    write(root, {
        "cmakeplus.toml": """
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
    run(cmakeplus, root, "build")
    run(cmakeplus, root, "build", "--config", "release")
    check(program(root, "debug", "app") == "base debug known", "when: debug defines")
    check(program(root, "release", "app") == "base release known", "when: release defines")
    print("ok: [[when]] blocks apply per configuration")


def test_tests(cmakeplus, work):
    root = os.path.join(work, "tests")
    write(root, {
        "cmakeplus.toml": """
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
    out = run(cmakeplus, root, "test", "--list")
    check(out.split() == ["unit", "[fast]", "failing", "[fast,", "broken]", "hang", "[slow]"], f"test --list:\n{out}")

    out = run(cmakeplus, root, "test", "unit")
    check("PASS" in out and "test result: ok. 1 passed" in out, f"test unit:\n{out}")
    check(not os.path.exists(os.path.join(root, "out", "debug", "bin", "failing" + EXE)),
          "test unit built tests that were not selected")

    junit = os.path.join(root, "report.xml")
    out = run(cmakeplus, root, "test", "--junit", junit, expect=4)
    check("FAIL" in out and "assertion failed: 1 == 2" in out, f"failure output not shown:\n{out}")
    check("TIMEOUT" in out and "hang" in out, f"timeout not reported:\n{out}")
    check("1 passed, 2 failed (3 total)" in out, f"summary:\n{out}")
    suite = ET.parse(junit).getroot()
    check(suite.get("tests") == "3" and suite.get("failures") == "2", f"junit counts: {suite.attrib}")

    out = run(cmakeplus, root, "test", "-l", "fast", "--exclude-label", "broken")
    check("1 passed, 0 failed (1 total)" in out, f"label filter:\n{out}")

    out = run(cmakeplus, root, "test", "units", expect=2)
    check("did you mean 'unit'?" in out, f"unknown test:\n{out}")
    out = run(cmakeplus, root, "test", "core", expect=2)
    check("'core' is not a test target" in out, f"non-test target:\n{out}")

    # `cmakeplus build` builds tests too, and stays a no-op afterwards.
    run(cmakeplus, root, "build")
    out = run(cmakeplus, root, "build")
    check("no work to do" in out, f"build after test is not a no-op:\n{out}")
    print("ok: cmakeplus test")


def test_workspace(cmakeplus, work):
    root = os.path.join(work, "ws")
    write(root, {
        "cmakeplus.toml": """
            format = 1
            [project]
            name = "ws"
            [workspace]
            members = ["libs/*", "app"]
        """,
        "libs/core/cmakeplus.toml": """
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
        "app/cmakeplus.toml": """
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
    out = run(cmakeplus, root, "build")
    check("CXX libs/core/src/core.cpp" in out and "CXX app/src/main.cpp" in out, f"workspace build:\n{out}")
    check(program(root, "debug", "app") == "42", "workspace: app output")
    check("no work to do" in run(cmakeplus, root, "build"), "workspace: second build is not a no-op")

    # Inside a member: build and test that member, with outputs at the workspace root.
    out = run(cmakeplus, os.path.join(root, "libs", "core"), "test")
    check("1 passed" in out and "core_tests" in out, f"test inside member:\n{out}")
    check(not os.path.exists(os.path.join(root, "libs", "core", "out")), "member build wrote its own out/")

    # A new member directory is noticed without touching the root manifest.
    write(root, {
        "libs/extra/cmakeplus.toml": """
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
    out = run(cmakeplus, root, "build")
    check("CXX libs/extra/src/extra.cpp" in out, f"new member not built:\n{out}")

    # Duplicate target names across members are an error.
    write(root, {"libs/extra/cmakeplus.toml": """
            format = 1
            [project]
            name = "extra"
            [target.core]
            type = "static"
        """})
    out = run(cmakeplus, root, "build", expect=2)
    check("error[E0501]" in out and "libs/core/cmakeplus.toml" in out, f"E0501 missing:\n{out}")
    print("ok: workspaces")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmakeplus", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    test_when(a.cmakeplus, a.work)
    test_tests(a.cmakeplus, a.work)
    test_workspace(a.cmakeplus, a.work)
    print("all feature checks passed")


if __name__ == "__main__":
    try:
        main()
    except Failure as e:
        print(f"FAILED: {e}", file=sys.stderr)
        sys.exit(1)
