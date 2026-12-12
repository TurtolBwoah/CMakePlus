#!/usr/bin/env python3
"""Benchmark harness (Doc 13): CMake+ against CMake + Ninja on the same project.

Tools (Doc 13 §13.2):
  F-N    cmakeplus build
  B-CN   cmake -G Ninja (matched flags), then ninja
  B-MN   meson setup (matched flags), then ninja      (only with --meson)
  F-S    CMake+ with [cache] backend = "sccache"     (only with --sccache)
  B-CNS  B-CN with CMAKE_CXX_COMPILER_LAUNCHER=sccache (only with --sccache)

Each tool builds its own copy of the project. Times are wall-clock seconds of
the whole command, including CMake+'s resolve and plan and CMake's configure
(for clean builds; reported separately as configure_s). The CMake build step
runs ninja directly, the fastest way to drive a CMake build tree.

Results go to a JSON file with machine metadata (Doc 13 §13.5); a summary
table with medians and the CMake+/CMake ratio is printed.
"""
import argparse
import datetime
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import time
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_synthetic  # noqa: E402

WINDOWS = os.name == "nt"


def run(cmd, cwd, env=None, check=True):
    t0 = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
    dt = time.perf_counter() - t0
    if check and p.returncode != 0:
        raise SystemExit(f"command failed ({p.returncode}): {' '.join(cmd)}\n{p.stdout}{p.stderr}")
    return dt, p.stdout + p.stderr


def version_of(cmd):
    try:
        out = subprocess.run(cmd, capture_output=True, text=True).stdout.strip().splitlines()
        return out[0] if out else ""
    except OSError:
        return ""


class CMakePlus:
    def __init__(self, name, exe, root, config, sccache=None):
        self.name, self.exe, self.root, self.config = name, exe, root, config
        if sccache:
            with open(os.path.join(root, "cmakeplus.toml"), "a", encoding="utf-8") as f:
                f.write(f'\n[cache]\nbackend = "sccache"\nprogram = "{sccache.replace(os.sep, "/")}"\n')

    def clean(self):
        for d in ("out", ".cmakeplus"):
            shutil.rmtree(os.path.join(self.root, d), ignore_errors=True)

    def build(self, jobs=None):
        cmd = [self.exe, "build", "-c", self.config]
        if jobs:
            cmd += ["-j", str(jobs)]
        dt, _ = run(cmd, self.root)
        return dt, None


class CMakeNinja:
    def __init__(self, name, root, config, ninja, sccache=None):
        self.name, self.root, self.config, self.ninja, self.sccache = name, root, config, ninja, sccache
        self.bdir = os.path.join(root, "build-cmake")

    def clean(self):
        shutil.rmtree(self.bdir, ignore_errors=True)

    def configure(self):
        cmd = ["cmake", "-S", self.root, "-B", self.bdir, "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={self.ninja}",
               f"-DCMAKE_BUILD_TYPE={'Debug' if self.config == 'debug' else 'Release'}"]
        if WINDOWS:
            # Matched to CMake+'s MSVC defaults (Doc 13 §13.1): /Z7, conformance, UTF-8.
            cmd += ["-DCMAKE_POLICY_DEFAULT_CMP0141=NEW", "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded",
                    "-DCMAKE_CXX_FLAGS=/EHsc /permissive- /Zc:__cplusplus /Zc:preprocessor /utf-8 /W3"]
        else:
            cmd += ["-DCMAKE_POSITION_INDEPENDENT_CODE=ON"]
        if self.sccache:
            cmd += [f"-DCMAKE_CXX_COMPILER_LAUNCHER={self.sccache}"]
        return run(cmd, self.root)[0]

    def build(self, jobs=None):
        cfg = 0.0
        if not os.path.exists(os.path.join(self.bdir, "build.ninja")):
            cfg = self.configure()
        cmd = [self.ninja, "-C", self.bdir]
        if jobs:
            cmd += ["-j", str(jobs)]
        dt, _ = run(cmd, self.root)
        return cfg + dt, cfg


class MesonNinja:
    """Meson + Ninja. Like CMake, the build step runs ninja directly (Meson's
    build.ninja re-runs meson itself when a meson.build changes)."""

    def __init__(self, name, root, config, ninja):
        self.name, self.root, self.config, self.ninja = name, root, config, ninja
        self.bdir = os.path.join(root, "build-meson")
        self.env = dict(os.environ, NINJA=ninja)

    def clean(self):
        shutil.rmtree(self.bdir, ignore_errors=True)

    def configure(self):
        # Static libraries are PIC by default in Meson (b_staticpic), as in
        # the CMake tree (CMAKE_POSITION_INDEPENDENT_CODE) and CMake+.
        cmd = ["meson", "setup", self.bdir, self.root, f"--buildtype={'debug' if self.config == 'debug' else 'release'}"]
        return run(cmd, self.root, env=self.env)[0]

    def build(self, jobs=None):
        cfg = 0.0
        if not os.path.exists(os.path.join(self.bdir, "build.ninja")):
            cfg = self.configure()
        cmd = [self.ninja, "-C", self.bdir]
        if jobs:
            cmd += ["-j", str(jobs)]
        dt, _ = run(cmd, self.root, env=self.env)
        return cfg + dt, cfg


EDIT_TEXT = {
    "comment": lambda n: f"\n// benchmark edit {n}\n",
    "code": lambda n: f"\nint benchmark_edit_{n}() {{ return {n}; }}\n",
}


def edit(root, rel, kind, n):
    path = os.path.join(root, rel)
    text = EDIT_TEXT[kind](n)
    if rel.endswith(".h") and kind == "code":
        text = f"\ninline int benchmark_edit_{n}() {{ return {n}; }}\n"
    with open(path, "a", encoding="utf-8", newline="\n") as f:
        f.write(text)
    # Strictly newer than the last build's outputs on coarse-mtime filesystems.
    time.sleep(0.02)


def summarize(xs):
    if not xs:
        return {}
    q = statistics.quantiles(xs, n=4) if len(xs) >= 2 else [xs[0]] * 3
    return {"median": statistics.median(xs), "min": min(xs), "max": max(xs), "iqr": q[2] - q[0], "n": len(xs)}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cmakeplus", required=True)
    ap.add_argument("--work", required=True, help="scratch directory (deleted first)")
    ap.add_argument("--scenarios", default=os.path.join(HERE, "scenarios.toml"))
    ap.add_argument("--project", help="benchmark this project instead of the synthetic one")
    ap.add_argument("--only", help="comma-separated scenario ids")
    ap.add_argument("--reps", type=int, help="override every scenario's repetitions")
    ap.add_argument("--size", help="synthetic size override: libs,tus,headers")
    ap.add_argument("--empty", action="store_true", help="near-empty TUs (tool overhead only)")
    ap.add_argument("--no-cmake", action="store_true", help="CMake+ only")
    ap.add_argument("--sccache", action="store_true", help="also run F-S and B-CNS")
    ap.add_argument("--meson", action="store_true", help="also run B-MN (meson on PATH; needs a meson.build)")
    ap.add_argument("--out", help="results JSON (default: <work>/results.json)")
    a = ap.parse_args()

    with open(a.scenarios, "rb") as f:
        spec = tomllib.load(f)
    defaults = spec.get("defaults", {})
    config = defaults.get("config", "debug")
    cmakeplus = os.path.abspath(a.cmakeplus)
    # The same ninja for every tool (Doc 13 §13.2): the one CMake+ ships next to itself.
    ninja = os.path.join(os.path.dirname(cmakeplus), "ninja" + (".exe" if WINDOWS else ""))
    if not os.path.exists(ninja):
        ninja = shutil.which("ninja")

    shutil.rmtree(a.work, ignore_errors=True)
    src = os.path.join(a.work, "src")
    if a.project:
        shutil.copytree(a.project, src, ignore=shutil.ignore_patterns("out", ".cmakeplus", "build*"))
        info = spec.get("files", {})
    else:
        p = dict(spec.get("project", {}))
        if a.size:
            p["libs"], p["tus"], p["headers"] = (int(x) for x in a.size.split(","))
        info = gen_synthetic.generate(src, p.get("libs", 10), p.get("tus", 20), p.get("headers", 10),
                                      p.get("fanout", 3), a.empty or p.get("empty", False))

    def copy(name):
        d = os.path.join(a.work, name)
        shutil.copytree(src, d)
        return d

    tools = [CMakePlus("F-N", cmakeplus, copy("F-N"), config)]
    if not a.no_cmake:
        tools.append(CMakeNinja("B-CN", copy("B-CN"), config, ninja))
    if a.meson:
        if not shutil.which("meson"):
            raise SystemExit("--meson: meson is not on PATH")
        tools.append(MesonNinja("B-MN", copy("B-MN"), config, ninja))
    sccache = shutil.which("sccache")
    if a.sccache:
        if not sccache:
            raise SystemExit("--sccache: sccache is not on PATH")
        tools.append(CMakePlus("F-S", cmakeplus, copy("F-S"), config, sccache))
        if not a.no_cmake:
            tools.append(CMakeNinja("B-CNS", copy("B-CNS"), config, ninja, sccache))

    only = set(a.only.split(",")) if a.only else None
    results = []
    counter = 0
    for sc in spec.get("scenario", []):
        if only and sc["id"] not in only:
            continue
        reps = a.reps or sc.get("reps", defaults.get("reps", 5))
        for jobs in sc.get("jobs", [None]):
            label = sc["id"] + (f" -j{jobs}" if jobs else "")
            times = {t.name: [] for t in tools}
            configure = {t.name: [] for t in tools}
            for _ in range(reps):
                for t in tools:  # interleaved (Doc 13 §13.5)
                    if sc["kind"] == "clean":
                        t.clean()
                    else:
                        t.build()  # warm: an untimed build first
                        if sc["kind"] == "edit":
                            counter += 1
                            edit(t.root, info[sc["file"]], sc.get("text", "code"), counter)
                    dt, cfg = t.build(jobs)
                    times[t.name].append(dt)
                    if cfg is not None:
                        configure[t.name].append(cfg)
            row = {"scenario": label, "kind": sc["kind"], "tools": {}}
            for t in tools:
                row["tools"][t.name] = summarize(times[t.name]) | {"samples": times[t.name]}
                if configure[t.name] and any(configure[t.name]):
                    row["tools"][t.name]["configure_s"] = summarize(configure[t.name])
            results.append(row)
            meds = {k: v["median"] for k, v in row["tools"].items()}
            ratio = "".join(f"  F-N/{b} = {meds['F-N'] / meds[b]:.2f}" for b in ("B-CN", "B-MN") if meds.get(b))
            print(f"{label:10} " + "  ".join(f"{k} {v:8.3f}s" for k, v in meds.items()) + ratio, flush=True)

    meta = {
        "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "machine": {"system": platform.system(), "release": platform.release(), "machine": platform.machine(),
                    "processor": platform.processor(), "cpus": os.cpu_count()},
        "versions": {"cmakeplus": version_of([cmakeplus, "--version"]), "cmake": version_of(["cmake", "--version"]),
                     "meson": version_of(["meson", "--version"]) if a.meson else "",
                     "ninja": version_of([ninja, "--version"]), "python": platform.python_version(),
                     "compiler": version_of(["cl"] if WINDOWS else [os.environ.get("CXX", "c++"), "--version"])},
        "project": a.project or {"synthetic": spec.get("project", {}), "size": a.size, "empty": a.empty},
        "config": config,
    }
    out = a.out or os.path.join(a.work, "results.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump({"meta": meta, "results": results}, f, indent=2)
    print(f"results: {out}")


if __name__ == "__main__":
    main()
