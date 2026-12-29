#!/usr/bin/env python3
"""Rebuild oracle (Doc 6 §6.8): after every mutation, an incremental build
must be indistinguishable from a clean build of the same sources.

For each step:
  1. apply a mutation to the workspace W and run an incremental build;
  2. move W aside, copy its sources to the same absolute path and build
     from scratch;
  3. compare the set of outputs, their bytes (objects, libraries,
     executables, generated files) and the program output.

Usage:
  oracle.py --wind BIN --corpus DIR --work DIR [--seed N --steps N] [--cache]

With --cache, incremental builds use Windhover's own cache ([cache] backend =
"windhover", Doc 7) in a cache folder kept across steps, so they restore
earlier results; every clean reference build gets an empty cache folder of
its own, so it compiles from scratch and a poisoned entry shows up as a
divergence.
Without --seed a fixed deterministic sequence runs (the PR gate). With
--seed, a random sequence of operators runs; a failure prints the seed and
the mutation history so it can be replayed.
"""
import argparse
import filecmp
import os
import random
import re
import shutil
import subprocess
import sys
import time

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
COMPARED_DIRS = ("bin", "lib", "obj", "gen")



def wait_until_writable(folder, seconds=10):
    """Waits until no process keeps a file under `folder` from being written."""
    deadline = time.monotonic() + seconds
    for d, _, names in os.walk(folder):
        for name in names:
            while time.monotonic() < deadline:
                try:
                    open(os.path.join(d, name), "r+b").close()
                    break
                except FileNotFoundError:
                    break
                except PermissionError:
                    time.sleep(0.05)


def kill_session(sid):
    """SIGKILLs every process of session `sid` (Linux /proc; elsewhere a no-op)."""
    import signal
    if not os.path.isdir("/proc"):
        return
    for _ in range(50):
        alive = []
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open(f"/proc/{pid}/stat", "rb") as f:
                    fields = f.read().rsplit(b")", 1)[1].split()
            except OSError:
                continue
            if int(fields[3]) == sid and fields[0] != b"Z":  # fields: state ppid pgrp session
                alive.append(int(pid))
        if not alive:
            return
        for pid in alive:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        time.sleep(0.02)

def same_meaning(a, b):
    """Whether two ELF objects have the same code and data, and the same debug
    information apart from how it is encoded. GCC numbers the addresses of split
    debug information in an order that unrelated declarations change."""
    if not sys.platform.startswith("linux"):
        return False

    def parts(path):
        stripped = path + ".stripped"
        subprocess.run(["objcopy", "--strip-debug", path, stripped], check=True, capture_output=True)
        with open(stripped, "rb") as f:
            code = f.read()
        os.remove(stripped)
        dumper = next((d for v in ("", *(f"-{n}" for n in range(30, 13, -1))) if (d := shutil.which("llvm-dwarfdump" + v))), None)
        if not dumper:
            return code, ""  # (readelf mixes up the strings of split DWARF 5)
        info = subprocess.run([dumper, "--debug-info", "--debug-line", path], capture_output=True, text=True, errors="replace").stdout
        # Offsets and indexes; names and line numbers stay.
        return code, re.sub(r"0x[0-9a-f]+|length = \S+|\(indexed \([0-9a-f]+\)", "", info).replace(path, "")
    return parts(a) == parts(b)


class Divergence(Exception):
    pass


class Oracle:
    def __init__(self, wind, corpus, work, config="debug", cache=False, component=False, lto=False,
                 project_pch=False, modules=False):
        self.wind = wind
        self.cache = os.path.join(work, "cache") if cache else None
        self.work = work
        self.corpus = corpus
        self.root = os.path.join(work, "w")
        self.aside = os.path.join(work, "w.incremental")
        self.config = config
        self.history = []
        self.snapshots = []  # with the cache: the sources at every step
        self.counter = 0
        shutil.rmtree(work, ignore_errors=True)
        shutil.copytree(corpus, self.root)
        self.modules = modules
        if modules:  # the small corpus with C++20 modules on top
            shutil.copytree(os.path.join(os.path.dirname(os.path.abspath(__file__)), "modules"), self.root, dirs_exist_ok=True)
            with open(self.path("windhover.toml"), encoding="utf-8") as f:
                text = f.read()
            with open(self.path("windhover.toml"), "w", encoding="utf-8", newline="\n") as f:
                f.write(re.sub(r'"(\w+/src)/\*\.cpp"', r'"\1/*.cpp", "\1/*.cppm"', text))
        if cache:
            with open(self.path("windhover.toml"), "a", encoding="utf-8", newline="\n") as f:
                f.write('\n[cache]\nbackend = "windhover"\n')
        # Doc 19 P8: static libraries built as shared ones, interface cutoff.
        extra = ('link_mode = "component"\n' if component else "") + ('lto = "thin"\n' if lto else "")
        if extra:
            text = open(self.path("windhover.toml"), encoding="utf-8").read()
            text = text.replace("[configs.debug]\n", "[configs.debug]\n" + extra, 1)
            with open(self.path("windhover.toml"), "w", encoding="utf-8", newline="\n") as f:
                f.write(text)
        if project_pch:
            # The unity corpus with precompiled headers that Windhover picks:
            # math.hpp is made large enough to be worth one.
            text = open(self.path("windhover.toml"), encoding="utf-8").read()
            text = re.sub(r"(?m)^(pch|unity|unity_exclude) = .*\n", "", text)
            with open(self.path("windhover.toml"), "w", encoding="utf-8", newline="\n") as f:
                f.write(text + "\n[defaults]\nstd_pch = true\nproject_pch = true\n")
            with open(self.path("core/include/core/math.hpp"), "a", encoding="utf-8", newline="\n") as f:
                f.write("#include <string>\n#include <vector>\n")
                f.writelines(f"inline int core_filler_{i}(int a) {{ return a + {i}; }}\n" for i in range(9000))
            # And one that half of its users include too: with Clang, its
            # precompiled header adds to the one of math.hpp.
            with open(self.path("core/include/core/more.hpp"), "w", encoding="utf-8", newline="\n") as f:
                f.write("#pragma once\n#include \"core/math.hpp\"\n")
                f.writelines(f"inline int core_more_{i}(int a) {{ return a - {i}; }}\n" for i in range(2000))
            for i in range(18):
                rel = f"core/src/u{i:02}.cpp"
                text = open(self.path(rel), encoding="utf-8").read()
                with open(self.path(rel), "w", encoding="utf-8", newline="\n") as f:
                    f.write('#include "core/more.hpp"\n' + text)
        self.project_pch = project_pch
        self.hits = 0

    # ---- helpers
    def path(self, rel):
        return os.path.join(self.root, rel)

    def build(self, root, config=None, cache_dir=None):
        env = None
        if self.cache:
            env = dict(os.environ, WINDHOVER_CACHE_DIR=cache_dir or self.cache)
        p = subprocess.run([self.wind, "build", "--config", config or self.config], cwd=root,
                           capture_output=True, text=True, encoding="utf-8", errors="replace", env=env)
        out = p.stdout + p.stderr
        if self.cache and not cache_dir:
            import re
            m = re.search(r"cache: (\d+) hit", out)
            self.hits += int(m.group(1)) if m else 0
        steps = [l.split("] ", 1)[1] for l in out.splitlines() if l.startswith("[") and "] " in l]
        return p.returncode, out, steps

    def touch_later(self, rel):
        # Strictly newer than every output, never in the future.
        time.sleep(0.02)
        os.utime(self.path(rel), None)

    def write(self, rel, text):
        os.makedirs(os.path.dirname(self.path(rel)), exist_ok=True)
        with open(self.path(rel), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        self.touch_later(rel)

    def append(self, rel, text):
        with open(self.path(rel), "a", encoding="utf-8", newline="\n") as f:
            f.write(text)
        self.touch_later(rel)

    def replace_in(self, rel, old, new):
        with open(self.path(rel), encoding="utf-8") as f:
            text = f.read()
        if old not in text:
            return False
        self.write(rel, text.replace(old, new, 1))
        return True

    def uid(self):
        self.counter += 1
        return self.counter

    # ---- mutation operators (each returns a description, or None if not applicable)
    def op_edit_cpp(self, rng):
        rel = rng.choice(["core/src/math.cpp", "core/src/scale.cpp", "gfx/src/value.cpp", "app/src/main.cpp"])
        self.append(rel, f"\nstatic int oracle_unused_{self.uid()} = 0;\n")
        return f"edit {rel}"

    def op_edit_header(self, rng):
        n = self.uid()
        rel = rng.choice(["core/include/core/math.hpp", "gfx/include/gfx/api.hpp"])
        self.append(rel, f"\ninline int oracle_inline_{n}() {{ return {n}; }}\n")
        return f"edit header {rel}"

    def op_touch(self, rng):
        rel = rng.choice(["core/src/math.cpp", "core/include/core/math.hpp", "windhover.toml"])
        self.touch_later(rel)
        return f"touch {rel}"

    def op_change_behavior(self, rng):
        n = self.uid()
        self.write("core/src/math.cpp",
                   f'#include "core/math.hpp"\nint core_add(int a, int b) {{ return a + b + {n % 5}; }}\n')
        return f"change core_add (+{n % 5})"

    def op_change_define(self, rng):
        n = self.uid() % 4 + 1
        with open(self.path("windhover.toml"), encoding="utf-8") as f:
            text = f.read()
        import re
        text = re.sub(r'"CORE_LEVEL=\d+"', f'"CORE_LEVEL={n}"', text)
        self.write("windhover.toml", text)
        return f"set CORE_LEVEL={n}"

    def op_add_source(self, rng):
        n = self.uid()
        rel = f"core/src/extra_{n}.cpp"
        self.write(rel, f"int core_extra_{n}() {{ return {n}; }}\n")
        return f"add {rel}"

    def op_remove_source(self, rng):
        extras = sorted(f for f in os.listdir(self.path("core/src")) if f.startswith("extra_") and f.endswith(".cpp"))
        if not extras:
            return None
        rel = "core/src/" + rng.choice(extras)
        os.remove(self.path(rel))
        time.sleep(0.02)
        return f"remove {rel}"

    def op_generator_same_output(self, rng):
        self.append("scripts/gen_config.py", f"# no-op change {self.uid()}\n")
        return "generator script edit, same output"

    def op_generator_new_output(self, rng):
        self.write("core/config.txt", f"{self.uid() * 3}\n")
        return "generator input change"

    def op_add_header_include(self, rng):
        n = self.uid()
        self.write(f"core/include/core/extra_{n}.hpp", f"#pragma once\n#define CORE_EXTRA_{n} {n}\n")
        self.append("core/src/scale.cpp", f'\n#include "core/extra_{n}.hpp"\nint core_use_{n}() {{ return CORE_EXTRA_{n}; }}\n')
        return f"add header extra_{n}.hpp and include it"

    def op_switch_config(self, rng):
        other = "release" if self.config == "debug" else "debug"
        code, out, _ = self.build(self.root, other)
        if code != 0:
            raise Divergence(f"build of {other} failed:\n{out}")
        return f"build {other} in between"

    def op_restore_older(self, rng):
        # A file replaced by an older copy (backup restore, some branch
        # switches): content changes but the mtime goes back (Doc 6 §6.4).
        rel = "core/src/math.cpp"
        st = os.stat(self.path(rel))
        n = self.uid()
        with open(self.path(rel), "w", encoding="utf-8", newline="\n") as f:
            f.write(f'#include "core/math.hpp"\nint core_add(int a, int b) {{ return a + b + {n % 7}; }}\n')
        os.utime(self.path(rel), (st.st_atime - 3600, st.st_mtime - 3600))
        return f"replace {rel} with an older copy"

    def op_shadow_header(self, rng):
        # A new header that an existing #include now resolves to instead
        # (the includer's own directory comes first for quoted includes).
        n = self.uid()
        self.write("app/src/gfx/api.hpp", open(self.path("gfx/include/gfx/api.hpp"), encoding="utf-8").read()
                   + f"\nint oracle_shadow_marker_{n} = {n};\n")
        return "add a header that shadows gfx/api.hpp for app"

    def op_edit_unity_member(self, rng):
        # Unity corpus only: a member of a unity chunk changes (first edit
        # isolates it from its chunk, Doc 18 L5).
        members = sorted(f for f in os.listdir(self.path("core/src")) if f.startswith("u"))
        if not members:
            return None
        rel = "core/src/" + rng.choice(members)
        self.append(rel, f"\nint oracle_member_{self.uid()}() {{ return 1; }}\n")
        return f"edit unity member {rel}"

    def op_edit_pch_header(self, rng):
        rel = "core/include/core/pch.h"
        if not os.path.exists(self.path(rel)):
            return None
        self.append(rel, f"\n#define ORACLE_PCH_{self.uid()} 1\n")
        return f"edit {rel}"

    def op_kill_build(self, rng):
        # Crash injection (Doc 6 §6.8, Doc 5 §5.11): change several sources
        # so their objects and everything linked from them change, start a
        # build, kill it and everything it spawned when the k-th action
        # starts, then let the checked build finish the job.
        n = self.uid()
        for rel in ("core/src/math.cpp", "core/src/scale.cpp", "gfx/src/value.cpp", "app/src/main.cpp"):
            self.append(rel, f"\nint oracle_killed_{n}_{os.path.basename(rel)[:-4]}() {{ return {n}; }}\n")
        env = dict(os.environ, WINDHOVER_CACHE_DIR=self.cache) if self.cache else None
        p = subprocess.Popen([self.wind, "build", "--config", self.config], cwd=self.root, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             start_new_session=not WINDOWS)
        k = rng.randint(1, 6)
        started = 0
        for line in iter(p.stdout.readline, b""):
            if line.startswith(b"["):
                started += 1
                if started == k:
                    break
        if WINDOWS:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(p.pid)], capture_output=True)
            # A tool that Ninja started while taskkill listed the tree survives it,
            # and a killed one can hold its output for a moment (LNK1104).
            wait_until_writable(self.path("out"))
        else:
            import signal
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            # Ninja starts each command in its own process group, so its
            # compiles survive killpg; an orphan still writing an object
            # would race the checked build. Kill the whole session.
            kill_session(p.pid)
        p.stdout.close()
        p.wait()
        return f"kill a build at action {k}" + ("" if started == k else f" (it finished after {started})")

    def op_modify_during_build(self, rng):
        # Doc 6 §6.5.3: a source changes after the k-th action of a build
        # started, so a compile may read the old content and still finish
        # after the change. The checked build must redo it.
        n = self.uid()
        for rel in ("core/src/scale.cpp", "gfx/src/value.cpp", "app/src/main.cpp"):
            self.append(rel, f"\nint oracle_during_{n}_{os.path.basename(rel)[:-4]}() {{ return {n}; }}\n")
        env = dict(os.environ, WINDHOVER_CACHE_DIR=self.cache) if self.cache else None
        p = subprocess.Popen([self.wind, "build", "--config", self.config], cwd=self.root, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        k = rng.randint(1, 3)
        started = 0
        rel = rng.choice(["core/src/scale.cpp", "gfx/src/value.cpp", "app/src/main.cpp",
                          "core/include/core/math.hpp"])
        for line in iter(p.stdout.readline, b""):
            if line.startswith(b"["):
                started += 1
                if started == k:
                    # No sleep: the edit must land while the build runs.
                    text = (f"\nint oracle_racy_{n}_{started}() {{ return {n + 1}; }}\n" if rel.endswith(".cpp")
                            else f"\ninline int oracle_racy_{n}() {{ return {n + 1}; }}\n")
                    for attempt in range(200):  # Windows: a running compiler can hold the file open
                        try:
                            with open(self.path(rel), "a", encoding="utf-8", newline="\n") as f:
                                f.write(text)
                            break
                        except PermissionError:
                            time.sleep(0.01)
        p.stdout.read()
        p.wait()
        return f"edit {rel} after action {k} of a running build"

    def op_corrupt_log(self, rng):
        # Damage the tail of a state file, as a crash or full disk can
        # (Doc 6 §6.8 "log recovery"), together with a source edit.
        candidates = [os.path.join("out", self.config, n) for n in (".ninja_log", ".ninja_deps", "inputs.sig", "shadows.sig")]
        candidates.append(os.path.join(".windhover", self.config, "graph.bin"))
        candidates = [c for c in candidates if os.path.exists(self.path(c))]
        if not candidates:
            return None
        rel = rng.choice(candidates)
        size = os.path.getsize(self.path(rel))
        n = min(size, rng.randint(1, 100))
        with open(self.path(rel), "r+b") as f:
            if rng.random() < 0.5:
                f.truncate(size - n)
                how = "truncate"
            else:
                f.seek(size - n)
                f.write(bytes(rng.randrange(256) for _ in range(n)))
                how = "garble"
        self.append("core/src/math.cpp", f"\nstatic int oracle_after_corrupt_{self.uid()} = 0;\n")
        return f"{how} the last {n} bytes of {rel.replace(os.sep, '/')}"

    def op_delete_header(self, rng):
        # Delete a header added by op_add_header_include, with or without
        # its #include (without: the build must fail, in both builds).
        extras = sorted(f for f in os.listdir(self.path("core/include/core")) if f.startswith("extra_"))
        if not extras:
            return None
        name = rng.choice(extras)
        n = name[len("extra_"):-len(".hpp")]
        os.remove(self.path("core/include/core/" + name))
        self.replace_in("core/src/scale.cpp",
                        f'\n#include "core/{name}"\nint core_use_{n}() {{ return CORE_EXTRA_{n}; }}\n', "\n")
        return f"delete header {name} and its include"

    def op_comment_edit(self, rng):
        # Doc 19 P3: a comment edit that moves no token skips the compile;
        # the outputs must still equal a clean build's.
        rel = rng.choice(["core/src/math.cpp", "core/include/core/math.hpp", "gfx/include/gfx/api.hpp"])
        how = rng.choice(["append", "trailing", "block"])
        with open(self.path(rel), encoding="utf-8") as f:
            text = f.read()
        lines = text.split("\n")
        if how == "append":
            text += f"// oracle note {self.uid()}\n"
        elif how == "trailing":
            i = rng.randrange(len(lines))
            lines[i] += f" // note {self.uid()}"
            text = "\n".join(lines)
        else:
            text = text.replace("\n", f"\n/* {self.uid()} */", 1) if not text.startswith("/*") else text
        self.write(rel, text)
        return f"comment edit ({how}) in {rel}"

    def op_move_token(self, rng):
        # An edit that only adds whitespace but moves tokens (line numbers,
        # columns): it must recompile, as debug info and __LINE__ change.
        rel = rng.choice(["core/src/math.cpp", "core/include/core/math.hpp", "app/src/main.cpp"])
        with open(self.path(rel), encoding="utf-8") as f:
            text = f.read()
        self.write(rel, rng.choice(["\n", " "]) + text)
        return f"whitespace that moves tokens in {rel}"

    def op_header_parts(self, rng):
        # ADR-011: only the files that use what changed in a header compile
        # again; in the others the line numbers move.
        if not os.path.exists(self.path("core/include/core/parts.hpp")):
            self.parts = {f"part{i}": i for i in range(4)}
            self.notes = 0
            for name in ("part0", "part1"):
                self.write(f"core/src/use_{name}.cpp",
                           f'#include "core/parts.hpp"\nint core_{name}() {{ return oracle::{name}(1) + oracle::Part{{}}.get(); }}\n')
        how = rng.choice(["body", "body", "add", "remove", "note", "note", "member"])
        name = rng.choice(["part0", "part1", "part2"])
        n = self.uid()
        if how == "body":
            self.parts[name] = n
        elif how == "add":
            self.parts = dict(sorted({**self.parts, f"part2_{n}": n}.items()))
        elif how == "remove":
            self.parts = {k: v for k, v in self.parts.items() if not k.startswith("part2_")}
        elif how == "note":
            self.notes = (self.notes + 1) % 4
        member = f"int more_{n} = {n};" if how == "member" else ""
        self.write("core/include/core/parts.hpp", "#pragma once\nnamespace oracle {\n" + "// note\n" * self.notes +
                   f"struct Part {{\n    int get() const {{ return value; }}\n    int value = 3;{member}\n}};\n" +
                   "".join(f"inline int {k}(int x) {{\n    return x + {v};\n}}\n" for k, v in self.parts.items()) + "}\n")
        return f"header parts: {how} {name if how == 'body' else ''}"

    def op_delete_output(self, rng):
        # Delete a build output by hand and change nothing else: the no-op
        # fast path (Doc 19 P4a) must notice and let Ninja rebuild it.
        base = self.path(os.path.join("out", self.config))
        outs = sorted(os.path.relpath(os.path.join(d, f), base) for top in ("bin", "lib", "obj")
                      for d, _, fs in os.walk(os.path.join(base, top)) for f in fs
                      if f.endswith((".o", ".obj", ".a", ".lib", ".so", ".dll", ".exe", ".dwo")) or "." not in f)
        if not outs:
            return None
        rel = rng.choice(outs)
        os.remove(os.path.join(base, rel))
        return f"delete output {rel.replace(os.sep, '/')}"

    def sources(self):
        files = {}
        for dirpath, dirnames, names in os.walk(self.root):
            dirnames[:] = [d for d in dirnames if d not in ("out", ".windhover", ".git")]
            for name in names:
                full = os.path.join(dirpath, name)
                with open(full, "rb") as f:
                    files[os.path.relpath(full, self.root)] = f.read()
        return files

    # ---- C++20 modules (--modules)
    INTERFACES = ("core/src/shape.cppm", "core/src/detail.cppm", "core/src/table.cppm", "gfx/src/canvas.cppm")

    def op_module_inline(self, rng):
        # Importers compile this body: all of them must follow, direct or not.
        n = self.uid()
        with open(self.path("core/src/shape.cppm"), encoding="utf-8") as f:
            text = f.read()
        self.write("core/src/shape.cppm", re.sub(r"core_add\(w \* w, \d+\)", f"core_add(w * w, {n})", text))
        return f"change Shape::area (+{n})"

    def op_module_template(self, rng):
        n = self.uid()
        with open(self.path("core/src/detail.cppm"), encoding="utf-8") as f:
            text = f.read()
        self.write("core/src/detail.cppm", re.sub(r"return y \+ x.*;", f"return y + x + {n};", text))
        return f"change the template of a partition (+{n})"

    def op_module_internal(self, rng):
        self.write("core/src/table.cppm", f"module core.shape:table;\nint table_entry(int i) {{ return i * {self.uid()}; }}\n")
        return "change an internal partition"

    def op_module_comment(self, rng):
        # The BMI stays, so importers must still get the right line numbers.
        rel = rng.choice(self.INTERFACES)
        with open(self.path(rel), encoding="utf-8") as f:
            lines = f.read().split("\n")
        i = rng.randrange(len(lines))
        lines[i] = lines[i].split("  //")[0] + f"  // note {'x' * rng.randrange(200)}"
        self.write(rel, "\n".join(lines))
        return f"comment edit in {rel}"

    def op_module_move_token(self, rng):
        rel = rng.choice(self.INTERFACES)
        with open(self.path(rel), encoding="utf-8") as f:
            text = f.read()
        self.write(rel, rng.choice(["\n", " "]) + text)
        return f"whitespace that moves tokens in {rel}"

    def op_module_add(self, rng):
        # New edges: a new module, imported by the interface everything else imports.
        n = self.uid()
        self.write(f"core/src/extra_{n}.cppm", f"export module core.extra_{n};\nexport constexpr int extra_{n} = {n};\n")
        with open(self.path("core/src/shape.cppm"), encoding="utf-8") as f:
            text = re.sub(r"(?m)^( *export import :detail;.*)$", rf"\1\nimport core.extra_{n};", f.read(), count=1)
        self.write("core/src/shape.cppm", text + f"\nexport int shape_extra_{n}() {{ return extra_{n}; }}\n")
        return f"add module core.extra_{n} and import it"

    def op_module_remove(self, rng):
        extras = sorted(f for f in os.listdir(self.path("core/src")) if f.startswith("extra_") and f.endswith(".cppm"))
        if not extras:
            return None
        n = rng.choice(extras)[len("extra_"):-len(".cppm")]
        os.remove(self.path(f"core/src/extra_{n}.cppm"))
        with open(self.path("core/src/shape.cppm"), encoding="utf-8") as f:
            text = "".join(line for line in f if not re.search(rf"\bextra_{n}\b", line))
        self.write("core/src/shape.cppm", text)
        return f"remove module core.extra_{n}"

    def op_module_drop_import(self, rng):
        # An edge goes away, or comes back.
        now = "import :table;\nint shape_sum(int a) { return table_entry(a) + twice(a); }"
        without = "int shape_sum(int a) { return twice(a); }"
        if not self.replace_in("core/src/shape_impl.cpp", now, without):
            self.replace_in("core/src/shape_impl.cpp", without, now)
        return "drop or restore the import of :table"

    MODULE_OPERATORS = ["op_module_inline", "op_module_template", "op_module_internal", "op_module_comment", "op_module_move_token",
                        "op_module_add", "op_module_remove", "op_module_drop_import"]

    def op_go_back(self, rng):
        # With the cache only: a branch switch to an earlier state of the
        # sources, sometimes in a clean build folder. Its results are in the
        # cache, and a wrong one restored here would differ from a clean build.
        if not self.cache or not self.snapshots:
            return None
        i = rng.randrange(len(self.snapshots))
        wanted, now = self.snapshots[i], self.sources()
        for rel in now.keys() - wanted.keys():
            os.remove(self.path(rel))
        time.sleep(0.02)
        for rel, data in wanted.items():
            if now.get(rel) != data:
                os.makedirs(os.path.dirname(self.path(rel)), exist_ok=True)
                with open(self.path(rel), "wb") as f:
                    f.write(data)
        clean = rng.random() < 0.5
        if clean:
            shutil.rmtree(self.path("out"), ignore_errors=True)
        return f"go back to the sources of step {i}" + (", clean" if clean else "")

    # Operators for gaps the plan schedules but that are not implemented yet;
    # run with --known-gaps to see them fail. (Empty right now.)
    KNOWN_GAPS = []

    OPERATORS = ["op_edit_cpp", "op_edit_header", "op_touch", "op_change_behavior", "op_change_define",
                 "op_add_source", "op_remove_source", "op_generator_same_output", "op_generator_new_output",
                 "op_add_header_include", "op_switch_config", "op_restore_older", "op_shadow_header",
                 "op_edit_unity_member", "op_edit_pch_header", "op_kill_build", "op_corrupt_log",
                 "op_delete_header", "op_modify_during_build", "op_delete_output",
                 "op_comment_edit", "op_move_token", "op_go_back", "op_header_parts", "op_header_parts"]

    # ---- comparison
    def outputs(self, root):
        base = os.path.join(root, "out", self.config)
        files = {}
        for d in COMPARED_DIRS:
            top = os.path.join(base, d)
            for dirpath, dirnames, filenames in os.walk(top):
                dirnames[:] = [x for x in dirnames if x != ".new"]
                for name in filenames:
                    # (.key: the cache's note on a precompiled header, if it was stored.)
                    if name.endswith((".d", ".rsp", ".ilk", ".exp", ".key")):
                        continue
                    # GNU ar's and objcopy's temporary files (mkstemp "stXXXXXX"
                    # next to the archive, or the object whose debug info is
                    # split off) are left behind when they are killed: tool
                    # debris, not an output anything reads.
                    # So is Clang's (<object>-<8 hex digits>.o.tmp).
                    if d in ("lib", "obj") and re.fullmatch(r"st[A-Za-z0-9]{6}|.+-[0-9a-f]{8}\.o\.tmp", name):
                        continue
                    full = os.path.join(dirpath, name)
                    files[os.path.relpath(full, base).replace("\\\\", "/")] = full
        return files

    def run_app(self, root):
        exe = os.path.join(root, "out", self.config, "bin", "app" + EXE)
        p = subprocess.run([exe], capture_output=True, text=True)
        return p.returncode, p.stdout

    def check_step(self, desc):
        self.history.append(desc)
        if self.cache:
            self.snapshots.append(self.sources())
        code, out, steps = self.build(self.root)
        if code != 0:
            raise Divergence(f"incremental build failed after '{desc}':\n{out}")
        incremental_steps = steps
        # Clean build of the same sources at the same absolute path.
        shutil.rmtree(self.aside, ignore_errors=True)
        os.rename(self.root, self.aside)
        try:
            shutil.copytree(self.aside, self.root, ignore=shutil.ignore_patterns("out", ".windhover"))
            # Keep the discovered toolchain: capturing the MSVC environment again
            # for every clean build took most of this test's time on Windows.
            found = os.path.join(".windhover", "toolchains")
            if os.path.isdir(os.path.join(self.aside, found)):
                shutil.copytree(os.path.join(self.aside, found), os.path.join(self.root, found))
            # Unity edit isolation is build state: the clean build uses the
            # same isolation set (Doc 18 L5). So is the choice of project PCHs.
            for cfg in ("debug", "release"):
                for state in ("unity-isolated.txt", "project-pch.txt"):
                    iso = os.path.join(self.aside, "out", cfg, state)
                    if os.path.exists(iso):
                        os.makedirs(os.path.join(self.root, "out", cfg), exist_ok=True)
                        shutil.copy2(iso, os.path.join(self.root, "out", cfg, state))
            fresh = os.path.join(self.work, "cache-reference") if self.cache else None
            if fresh:
                shutil.rmtree(fresh, ignore_errors=True)
            code, out, _ = self.build(self.root, cache_dir=fresh)
            if code != 0:
                raise Divergence(f"clean build failed after '{desc}':\n{out}")
            inc, clean = self.outputs(self.aside), self.outputs(self.root)
            # A killed tool leaves its temp file: lld-link app.pdb.tmp1234abc,
            # Clang main-1234abcd.o.tmp, Windhover core.interface.tmp1234.0. Nothing reads them.
            # Also llvm-ar: libcore.a.temp-archive-e0caeee.a.
            inc = {k: v for k, v in inc.items() if not re.search(r"\.tmp[0-9a-f]+(\.\d+)?$|-[0-9a-f]{8}\.\w+\.tmp$|\.temp-archive-[0-9a-f]+\.a$", k)}
            if set(inc) != set(clean):
                raise Divergence(f"output sets differ after '{desc}':\n  only incremental: "
                                 f"{sorted(set(inc) - set(clean))}\n  only clean: {sorted(set(clean) - set(inc))}")
            # Precompiled headers are not byte-reproducible (GCC and MSVC embed
            # addresses and paths; Doc 6 §6.6), nor are PDBs even with /Brepro,
            # so only their presence counts. A module's BMI differs in the
            # comments of its source when it was kept.
            differing = [k for k in sorted(inc)
                         if not k.endswith((".gch", ".pch", ".pdb", ".pcm", ".gcm", ".ifc")) and not filecmp.cmp(inc[k], clean[k], shallow=False)]
            # An object kept after a header edit (ADR-011) says the same, not
            # always in the same bytes; then what is made of it differs too.
            objects = [k for k in differing if k.endswith((".o", ".dwo"))]
            if objects and all(same_meaning(inc[k], clean[k]) for k in objects):
                differing = [k for k in differing if k not in objects and not k.startswith(("lib/", "bin/"))]
            if differing:
                raise Divergence(f"stale outputs after '{desc}': {differing}\n  incremental steps: {incremental_steps}")
            if self.run_app(self.aside) != self.run_app(self.root):
                raise Divergence(f"program output differs after '{desc}': "
                                 f"{self.run_app(self.aside)} vs {self.run_app(self.root)}")
        finally:
            shutil.rmtree(self.root, ignore_errors=True)
            os.rename(self.aside, self.root)
        return incremental_steps

    def run(self, ops, rng):
        code, out, _ = self.build(self.root)
        if code != 0:
            raise Divergence(f"initial build failed:\n{out}")
        if self.project_pch and "PCH core/include/core/math.hpp" not in out:
            raise Divergence(f"math.hpp is not precompiled, so this tests nothing:\n{out}")
        for name in ops:
            desc = getattr(self, name)(rng)
            if desc is None:
                continue
            steps = self.check_step(desc)
            print(f"ok  {desc:45} ({len(steps)} actions)")


DETERMINISTIC = ["op_edit_cpp", "op_touch", "op_edit_header", "op_change_behavior", "op_change_define",
                 "op_add_source", "op_remove_source", "op_generator_same_output", "op_generator_new_output",
                 "op_add_header_include", "op_switch_config", "op_restore_older", "op_shadow_header",
                 "op_edit_unity_member", "op_edit_unity_member", "op_edit_pch_header",
                 "op_edit_header", "op_change_define", "op_kill_build", "op_corrupt_log",
                 "op_add_header_include", "op_delete_header", "op_kill_build", "op_corrupt_log",
                 "op_modify_during_build", "op_modify_during_build", "op_modify_during_build",
                 "op_delete_output", "op_edit_cpp", "op_delete_output",
                 "op_comment_edit", "op_comment_edit", "op_move_token", "op_comment_edit", "op_move_token",
                 "op_comment_edit", "op_go_back", "op_go_back", "op_edit_header", "op_go_back", "op_go_back"] + 14 * ["op_header_parts"]


DETERMINISTIC_MODULES = ["op_module_inline", "op_module_comment", "op_module_comment", "op_module_template", "op_module_comment",
                         "op_module_add", "op_module_inline", "op_module_internal", "op_module_drop_import", "op_module_internal",
                         "op_module_drop_import", "op_module_move_token", "op_module_comment", "op_module_remove", "op_edit_header",
                         "op_generator_new_output", "op_kill_build", "op_module_add", "op_modify_during_build", "op_module_move_token",
                         "op_delete_output", "op_module_template"]


def main():
    os.environ["WINDHOVER_BACKGROUND"] = "0"  # the trees are moved and deleted right after a build
    ap = argparse.ArgumentParser()
    ap.add_argument("--wind", required=True)
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--seed", type=int)
    ap.add_argument("--steps", type=int, default=30)
    ap.add_argument("--known-gaps", action="store_true", help="also run operators for unimplemented checks")
    ap.add_argument("--cache", action="store_true", help="incremental builds use the windhover cache")
    ap.add_argument("--component", action="store_true", help='debug uses link_mode = "component"')
    ap.add_argument("--lto", action="store_true", help='debug uses lto = "thin"')
    ap.add_argument("--project-pch", action="store_true", help="the unity corpus with project_pch instead of unity builds")
    ap.add_argument("--modules", action="store_true", help="the small corpus with C++20 modules")
    a = ap.parse_args()
    rng = random.Random(a.seed if a.seed is not None else 0)
    pool = Oracle.OPERATORS + (Oracle.KNOWN_GAPS if a.known_gaps else [])
    if a.modules:
        pool = pool + 2 * Oracle.MODULE_OPERATORS
    ops = DETERMINISTIC + (DETERMINISTIC_MODULES if a.modules else []) if a.seed is None else [rng.choice(pool) for _ in range(a.steps)]
    if a.known_gaps and a.seed is None:
        ops = ops + Oracle.KNOWN_GAPS
    o = Oracle(os.path.abspath(a.wind), os.path.abspath(a.corpus), os.path.abspath(a.work), cache=a.cache,
               component=a.component, lto=a.lto, project_pch=a.project_pch, modules=a.modules)
    try:
        o.run(ops, rng)
    except Divergence as e:
        print(f"DIVERGENCE: {e}", file=sys.stderr)
        print(f"seed: {a.seed}  history: {o.history}", file=sys.stderr)
        sys.exit(1)
    print(f"oracle: {len(o.history)} steps, zero divergences" + (f", {o.hits} cache hits" if a.cache else ""))
    if a.cache and o.hits == 0:
        print("oracle: the cache never hit; the --cache run tested nothing", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
