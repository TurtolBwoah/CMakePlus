#!/usr/bin/env python3
"""End-to-end acceptance test for the M1 walking skeleton (Doc 16 §16.10).

Copies examples/skeleton to a scratch directory and drives the real
cmakeplus binary through:

  A1  clean Debug and Release builds succeed and the program runs
  A2  a second build does no work
  A3  a header edit rebuilds exactly the TUs that include it; an
      implementation-only edit in the DLL does not relink the executable
      on Windows (import library restat), and does on ELF platforms
  A4  changing a define in cmakeplus.toml rebuilds only that target
  +   adding and removing a source file is noticed (glob re-evaluation)
  +   compile_commands.json is written and lists every source
"""
import argparse
import json
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
STEP = re.compile(r"^\[\d+/\d+\] (.*)$")


class Failure(Exception):
    pass


def checksum_places(root, rel):
    """The files in out/debug that hold the SHA-256 of a source, and how often."""
    with open(os.path.join(root, rel), "rb") as f:
        digest = hashlib.sha256(f.read()).digest()
    places = []
    for d, _, files in os.walk(os.path.join(root, "out", "debug")):
        for name in files:
            path = os.path.join(d, name)
            with open(path, "rb") as f:
                n = f.read().count(digest)
            if n and not name.endswith(".ilk"):
                places.append((os.path.relpath(path, root), n))
    return sorted(places)


def check(cond, msg):
    if not cond:
        raise Failure(msg)


class Project:
    def __init__(self, cmakeplus, root):
        self.cmakeplus = cmakeplus
        self.root = root

    def run(self, *args, expect=0):
        p = subprocess.run([self.cmakeplus, *args], cwd=self.root, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        out = p.stdout + p.stderr
        if p.returncode != expect:
            raise Failure(f"cmakeplus {' '.join(args)} exited {p.returncode}, expected {expect}:\n{out}")
        return out

    def build(self, *args):
        out = self.run("build", *args)
        steps = [m.group(1) for m in (STEP.match(l.strip()) for l in out.splitlines()) if m]
        return out, steps

    def touch_edit(self, rel, append):
        path = os.path.join(self.root, rel)
        with open(path, "a", encoding="utf-8") as f:
            f.write(append)
        # Make sure the mtime is strictly newer than the outputs of the last
        # build (never in the future: Ninja would then rebuild forever).
        time.sleep(0.05)
        os.utime(path, None)

    def program(self, config):
        exe = os.path.join(self.root, "out", config, "bin", "app" + EXE)
        p = subprocess.run([exe], capture_output=True, text=True)
        check(p.returncode == 0, f"app exited {p.returncode}: {p.stdout}{p.stderr}")
        return p.stdout.strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmakeplus", required=True)
    ap.add_argument("--example", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()

    root = os.path.join(a.work, "skeleton")
    shutil.rmtree(root, ignore_errors=True)
    shutil.copytree(a.example, root, ignore=shutil.ignore_patterns("out", ".cmakeplus", "compile_commands.json"))
    p = Project(os.path.abspath(a.cmakeplus), root)

    # A1: clean builds in both configs, and the program runs.
    for config in ("debug", "release"):
        out, steps = p.build("-c", config)
        check(len(steps) == 7, f"A1 {config}: expected 7 steps, got {steps}\n{out}")
        check(p.program(config) == "skeleton: (3, 4) |5|", f"A1 {config}: wrong output")
    print("A1 ok: clean debug and release builds run")

    # A2: no-op.
    out, steps = p.build()
    check(not steps and "no work to do" in out, f"A2: expected no work, got {steps}\n{out}")
    print("A2 ok: second build is a no-op")

    # What a build after an edit records from the files it read alone equals a
    # recording of everything (exec/prepass.cpp, recordRanInputs).
    records = [os.path.join(root, "out", "debug", f) for f in ("inputs.sig", "shadows.sig", "tokens.sig", "uptodate.sig")]

    def read_records():
        texts = []
        for f in records:
            with open(f, encoding="utf-8") as fh:
                texts.append(fh.read())
        return texts
    p.touch_edit(os.path.join("mathlib", "src", "vec.cpp"), "\nint mathlib_private_helper() { return 2; }\n")
    out, steps = p.build()
    check(any("mathlib/src/vec.cpp" in s for s in steps), f"records: vec.cpp not rebuilt: {steps}")
    after_edit = read_records()
    for f in records:
        os.remove(f)
    out, steps = p.build()
    check(not steps, f"records: expected no steps, got {steps}\n{out}")
    for f, edited, full in zip(records, after_edit, read_records()):
        check(edited == full, f"records: {os.path.basename(f)} differs after an edit:\n{edited}\n--- everything:\n{full}")
    # A save by rename changes the folder; the next build notes that once.
    source = os.path.join(root, "mathlib", "src", "vec.cpp")
    shutil.copyfile(source, source + ".tmp")
    os.remove(source + ".tmp")
    for f in range(2):
        out, steps = p.build()
        check(not steps, f"records: a changed folder rebuilt {steps}")
    print("records ok: an edit records what a full recording does")

    # A3a: a header edit that may matter to everybody rebuilds exactly the TUs that include it.
    p.touch_edit(os.path.join("mathlib", "include", "mathlib", "vec.h"), "\n#pragma pack()\n")
    out, steps = p.build()
    compiled = sorted(s.split(" ", 1)[1] for s in steps if s.startswith("CXX "))
    check(compiled == ["app/src/main.cpp", "mathlib/src/vec.cpp", "render/src/canvas.cpp"],
          f"A3: header edit compiled {compiled}")
    # Early cutoff (Doc 18 L4): this one changes no object, so
    # nothing is archived or linked.
    others = [s for s in steps if not s.startswith("CXX ")]
    if WINDOWS:
        print(f"A3a: steps after the comment-only edit besides compiles: {others}")
    else:
        check(not others, f"A3a: comment-only header edit archived or linked: {steps}")
    print("A3 ok: header edit rebuilt exactly the including TUs")

    # A3c: pre-compile cutoff (Doc 19 P3): a comment edit that moves no token
    # compiles nothing with GCC, Clang 21+, MSVC and clang-cl (on Linux, older
    # Clang checksums sources in debug info, so there it compiles, and early
    # cutoff stops at the objects).
    header = os.path.join("mathlib", "include", "mathlib", "vec.h")
    old_places = checksum_places(root, header)
    p.touch_edit(header, "// a comment\n")
    out, steps = p.build()
    if WINDOWS:  # as in A3a: MSVC objects change with the header's checksum
        print(f"A3c: steps after the comment edit: {steps}")
    else:
        check(all(s.startswith("CXX ") for s in steps), f"A3c: comment edit archived or linked: {steps}")
    patched = "with MSVC" in out or ("with clang-cl" in out and "23.1.7" not in out)
    if "with GCC" in out or patched or "23.1.7" in out:  # CMake+ Clang
        check(not steps, f"A3c: comment edit compiled: {steps}")
    if patched:
        # The new checksum took the old one's place in every object, library
        # and PDB, exactly as a compile would have written it.
        places = checksum_places(root, header)
        check(places == old_places and {".obj", ".pdb"} <= {os.path.splitext(f)[1] for f, _ in places},
              f"A3c: checksums were in {old_places}, are in {places}")
        # A linker takes the changed objects, and new ones hold the same.
        for kinds in ((".lib", ".exe", ".dll", ".pdb", ".ilk"), (".obj",)):
            for d, _, files in os.walk(os.path.join(root, "out", "debug")):
                for name in files:
                    if name.endswith(kinds):
                        os.remove(os.path.join(d, name))
            p.build()
            # (An incremental link leaves the modules it replaced in the PDB, so no counts.)
            after = checksum_places(root, header)
            check([f for f, _ in after] == [f for f, _ in places], f"A3c: without {kinds}: {after}, not {places}")
            p.program("debug")
        print(f"A3 ok: checksums updated in {len(places)} files")
    print(f"A3 ok: comment-only header edit ran {len(steps)} steps")

    # A3b: an implementation-only change inside the DLL.
    p.touch_edit(os.path.join("render", "src", "format.cpp"), "\nint render_private_helper() { return 1; }\n")
    out, steps = p.build()
    relinked_app = any(s.startswith("LINK") and "bin/app" in s for s in steps)
    check(any("render/src/format.cpp" in s for s in steps), f"A3b: format.cpp not rebuilt: {steps}")
    if WINDOWS:
        check(not relinked_app, f"A3b: app.exe relinked although render.lib is unchanged: {steps}")
        print("A3 ok: DLL implementation edit did not relink app.exe (import-lib restat)")
    else:
        check(relinked_app, f"A3b: expected app to relink against the new .so: {steps}")
        print("A3 ok: DLL implementation edit relinked the ELF consumer")
    check(p.program("debug") == "skeleton: (3, 4) |5|", "A3: wrong output after rebuild")

    # A4: changing a define in the manifest rebuilds exactly that target's objects.
    manifest = os.path.join(root, "cmakeplus.toml")
    with open(manifest, encoding="utf-8") as f:
        text = f.read()
    text = text.replace('defines = ["RENDER_BUILDING"]', 'defines = ["RENDER_BUILDING", "RENDER_EXTRA=1"]')
    with open(manifest, "w", encoding="utf-8") as f:
        f.write(text)
    out, steps = p.build()
    compiled = sorted(s.split(" ", 1)[1] for s in steps if s.startswith("CXX "))
    check(compiled == ["render/src/canvas.cpp", "render/src/format.cpp"], f"A4: define change compiled {compiled}")
    print("A4 ok: a define change rebuilt only the affected target")

    # Globs: a new file is picked up, a removed file is dropped.
    new = os.path.join(root, "app", "src", "extra.cpp")
    with open(new, "w", encoding="utf-8") as f:
        f.write("int extra() { return 1; }\n")
    out, steps = p.build()
    check(any("app/src/extra.cpp" in s for s in steps), f"glob: new file not compiled: {steps}")
    os.remove(new)
    out, steps = p.build()
    check(any(s.startswith("LINK") and "bin/app" in s for s in steps), f"glob: removal did not relink: {steps}")
    out, steps = p.build()
    check(not steps, f"glob: not a no-op after removal: {steps}")
    print("ok: added and removed sources are noticed")

    # compile_commands.json
    with open(os.path.join(root, "compile_commands.json"), encoding="utf-8") as f:
        cc = json.load(f)
    files = sorted(os.path.relpath(e["file"], root).replace("\\", "/") for e in cc)
    check(files == ["app/src/main.cpp", "mathlib/src/vec.cpp", "render/src/canvas.cpp", "render/src/format.cpp"],
          f"compile_commands.json lists {files}")
    print("ok: compile_commands.json")

    # Errors are reported with a non-zero exit code and the manifest location.
    with open(manifest, "a", encoding="utf-8") as f:
        f.write('\n[target.broken]\ntype = "executable"\ndeps = ["mathlibb"]\n')
    out = p.run("build", expect=2)
    check("error[E0201]" in out and "did you mean 'mathlib'?" in out, f"diagnostic missing:\n{out}")
    print("ok: manifest errors are reported")

    # clean
    p.run("clean", "--all")
    check(not os.path.exists(os.path.join(root, "out")), "clean --all left out/")
    print("all skeleton checks passed")


if __name__ == "__main__":
    try:
        main()
    except Failure as e:
        print(f"FAILED: {e}", file=sys.stderr)
        sys.exit(1)
