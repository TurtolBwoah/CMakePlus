#!/usr/bin/env python3
"""Self-hosting check (stage B2, Doc 11 §11.2).

Copies the sources that cmakeplus.toml needs into a work directory, then:
  stage 2: the given cmakeplus (stage 1, e.g. the CMake-built B0 binary)
           builds CMake+ from cmakeplus.toml in release and runs its unit tests;
  stage 3: the stage 2 binary cleans and builds the same tree again.
Under the release config's deterministic flags, stage 2 and stage 3 must be
bitwise identical, and both must pass the unit tests. On ELF the comparison
leaves out debug info and the build ID (a hash that covers it): GCC's .gch
files are not reproducible, so DWARF from sources that use the shared std PCH
varies between builds, while the code does not.
"""
import argparse
import filecmp
import os
import shutil
import subprocess
import sys

EXE = ".exe" if os.name == "nt" else ""
COPY = ["cmakeplus.toml", "src", "tests/unit", "tests/manifest",
        "third_party/blake3", "third_party/catch2", "third_party/flamegrapher", "third_party/tomlplusplus",
        "third_party/zstd", "third_party/ninja/src/thin_archive.cc", "third_party/ninja/src/thin_archive.h"]


def run(cmd, cwd):
    print("$", " ".join(cmd), flush=True)
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        print(p.stdout + p.stderr)
        sys.exit(f"FAILED: {' '.join(cmd)} exited {p.returncode}")
    return p.stdout + p.stderr


def same_binary(a, b, work):
    if filecmp.cmp(a, b, shallow=False):
        return True
    objcopy = shutil.which("objcopy")
    if os.name == "nt" or not objcopy:
        return False
    stripped = []
    for i, path in enumerate((a, b)):
        out = os.path.join(work, f"stripped{i}")
        run([objcopy, "--strip-debug", "--remove-section=.note.gnu.build-id", path, out], work)
        stripped.append(out)
    return filecmp.cmp(*stripped, shallow=False)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmakeplus", required=True, help="stage 1 binary")
    ap.add_argument("--source", required=True, help="the CMake+ repository")
    ap.add_argument("--work", required=True)
    ap.add_argument("--jobs", default="")
    a = ap.parse_args()

    shutil.rmtree(a.work, ignore_errors=True)
    for rel in COPY:
        src, dst = os.path.join(a.source, rel), os.path.join(a.work, rel)
        if os.path.isdir(src):
            shutil.copytree(src, dst)
        else:
            os.makedirs(os.path.dirname(dst) or a.work, exist_ok=True)
            shutil.copy2(src, dst)
    jobs = ["-j", a.jobs] if a.jobs else []
    # Stage 1 may not have a ninja next to it; any ninja on PATH works for this check.
    built = os.path.join(a.work, "out", "release", "bin", "cmakeplus" + EXE)
    stage2 = os.path.join(a.work, "stage2" + EXE)

    out = run([a.cmakeplus, "build", "-c", "release", *jobs], a.work)
    if "warning" in out.lower():
        print(out)
        sys.exit("FAILED: the self-hosted build printed warnings")
    run([a.cmakeplus, "test", "-c", "release", "--no-build"], a.work)
    shutil.copy2(built, stage2)
    print("ok: stage 2 built and tested")

    run([stage2, "clean", "-c", "release"], a.work)
    run([stage2, "build", "-c", "release", *jobs], a.work)
    run([stage2, "test", "-c", "release", "--no-build"], a.work)
    if not same_binary(stage2, built, a.work):
        sys.exit("FAILED: stage 2 and stage 3 binaries differ")
    print("ok: stage 3 is bitwise identical to stage 2")


if __name__ == "__main__":
    main()
