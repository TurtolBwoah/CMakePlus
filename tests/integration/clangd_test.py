#!/usr/bin/env python3
"""Acceptance A6 (Doc 16 §16.10): clangd resolves every file of the skeleton
example from cmakeplus's compile_commands.json. Runs `clangd --check` on each
entry (it parses the file and exercises hover, go-to-definition and other
features at each token) and fails on any error. Also checks a target with a
PCH, std_pch and unity, whose compile commands force-include generated
headers. Exit code 77 (skipped) without clangd."""
import argparse
import json
import os
import shutil
import subprocess
import sys


def find_clangd():
    for name in ["clangd"] + [f"clangd-{v}" for v in range(30, 13, -1)]:
        if p := shutil.which(name):
            return p
    return None


def check_project(clangd, cmakeplus, root):
    r = subprocess.run([cmakeplus, "-C", root, "build"], capture_output=True, text=True)
    if r.returncode != 0:
        return [f"build failed in {root}:\n{r.stdout}{r.stderr}"]
    with open(os.path.join(root, "compile_commands.json"), encoding="utf-8") as f:
        entries = json.load(f)
    problems = []
    for e in entries:
        r = subprocess.run([clangd, f"--check={e['file']}", f"--compile-commands-dir={root}"],
                           capture_output=True, text=True, timeout=300)
        log = r.stdout + r.stderr
        errors = [l for l in log.splitlines() if l.startswith("E[")]
        if r.returncode != 0 or errors or "All checks completed, 0 errors" not in log:
            problems.append(f"{e['file']}:\n  " + "\n  ".join(errors[:10] or log.splitlines()[-5:]))
    if not entries:
        problems.append(f"{root}: compile_commands.json is empty")
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmakeplus", required=True)
    ap.add_argument("--source", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    clangd = find_clangd()
    if not clangd:
        print("clangd not found; skipping")
        return 77
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    skeleton = os.path.join(a.work, "skeleton")
    shutil.copytree(os.path.join(a.source, "examples", "skeleton"), skeleton,
                    ignore=shutil.ignore_patterns("out", ".cmakeplus"))
    fast = os.path.join(a.work, "fast")
    os.makedirs(os.path.join(fast, "src"))
    with open(os.path.join(fast, "cmakeplus.toml"), "w", encoding="utf-8") as f:
        f.write('format = 1\n[project]\nname = "fast"\n[configs.debug]\nunity = { enabled = true, batch = 2 }\n'
                '[target.core]\ntype = "static"\nsources = ["src/c*.cpp"]\npch = "src/pch.h"\n'
                '[target.std]\ntype = "static"\nsources = ["src/s*.cpp"]\nstd_pch = true\n')
    files = {
        "src/pch.h": "#pragma once\n#include <string>\n#define FROM_PCH 1\n",
        "src/c1.cpp": "int c1() { return FROM_PCH + int(std::string(\"ab\").size()); }\n",
        "src/c2.cpp": "int c1();\nint c2() { return c1() * FROM_PCH; }\n",
        "src/s1.cpp": "#include <vector>\nint s1() { return int(std::vector<int>{1}.size()); }\n",
    }
    for rel, text in files.items():
        with open(os.path.join(fast, rel), "w", encoding="utf-8") as f:
            f.write(text)
    problems = check_project(clangd, a.cmakeplus, skeleton) + check_project(clangd, a.cmakeplus, fast)
    if problems:
        print("FAIL: clangd reported problems:\n" + "\n".join(problems))
        return 1
    print(f"clangd: ok ({clangd})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
