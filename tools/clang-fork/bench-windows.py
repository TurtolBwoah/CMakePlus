#!/usr/bin/env python3
"""Compares clang-cl builds on Windows: a clean Release build of CMake+ with
each compiler, then single compiles of a few heavy CMake+ files, interleaved
over many rounds (minimum wall time counts; CI runners are noisy). Objects are
built with /Brepro and compared byte for byte with the first compiler's.
Run inside a Visual Studio x64 developer environment.
  bench-windows.py <work-dir> <rounds> <label>=<bin-dir> [<label>=<bin-dir>...]"""
import json
import os
import re
import shutil
import subprocess
import sys
import time

FILES = ["src/model/model.cpp", "src/exec/ninja.cpp", "src/manifest/manifest.cpp", "src/cli/build.cpp"]


def main():
    work, rounds, specs = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    compilers = [(s.split("=", 1)[0], os.path.join(s.split("=", 1)[1], "clang-cl.exe")) for s in specs]
    os.makedirs(work, exist_ok=True)
    build = os.path.join(work, "build")

    print("clean Release build of CMake+ (wall seconds):")
    for label, cc in compilers:
        shutil.rmtree(build, ignore_errors=True)
        subprocess.run(["cmake", "-S", repo, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                        f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_CXX_COMPILER={cc}",
                        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"], check=True, capture_output=True)
        start = time.perf_counter()
        subprocess.run(["ninja", "-C", build], check=True, capture_output=True)
        print(f"  {label:10} {time.perf_counter() - start:7.1f}", flush=True)

    with open(os.path.join(build, "compile_commands.json")) as f:
        db = {os.path.normcase(os.path.normpath(e["file"])): e for e in json.load(f)}
    cmds = []
    for rel in FILES:
        e = db[os.path.normcase(os.path.normpath(os.path.join(repo, rel)))]
        # Kept as a string: re-splitting it mangles quoted -D values on Windows.
        cmd = re.sub(r'\s[/-]F[od]\S+', '', e["command"])
        rest = cmd[cmd.index('"', 1) + 1:] if cmd.startswith('"') else cmd[cmd.index(" "):]
        cmds.append((rel, e["directory"], rest))

    best = {(label, rel): float("inf") for label, _ in compilers for rel, _, _ in cmds}
    for _ in range(rounds):
        for rel, cwd, args in cmds:
            for label, cc in compilers:
                obj = os.path.join(work, f"{label}-{os.path.basename(rel)}.obj")
                start = time.perf_counter()
                p = subprocess.run(f'"{cc}" /Brepro "/Fo{obj}"{args}', cwd=cwd, capture_output=True, text=True)
                if p.returncode:
                    sys.exit(f"{label} failed on {rel}:\n{p.stdout}{p.stderr}")
                best[(label, rel)] = min(best[(label, rel)], time.perf_counter() - start)

    print(f"\nsingle compiles, best of {rounds} (wall seconds):")
    print(f"  {'file':28}" + "".join(f"{label:>11}" for label, _ in compilers))
    for rel, _, _ in cmds:
        print(f"  {rel:28}" + "".join(f"{best[(label, rel)]:11.3f}" for label, _ in compilers))
    totals = {label: sum(best[(label, rel)] for rel, _, _ in cmds) for label, _ in compilers}
    print(f"  {'total':28}" + "".join(f"{totals[label]:11.3f}" for label, _ in compilers))
    first = compilers[0][0]
    for label, _ in compilers[1:]:
        print(f"  {label} vs {first}: {100 * (totals[label] / totals[first] - 1):+.1f}%")

    print("\nobjects (/Brepro) identical to the first compiler's:")
    for label, _ in compilers[1:]:
        same = [open(os.path.join(work, f"{first}-{os.path.basename(r)}.obj"), "rb").read() ==
                open(os.path.join(work, f"{label}-{os.path.basename(r)}.obj"), "rb").read() for r, _, _ in cmds]
        print(f"  {label}: {sum(same)} of {len(same)}")


if __name__ == "__main__":
    main()
