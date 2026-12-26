#!/usr/bin/env python3
"""Build one project with CMake, Meson and CMake+ and record the time of every step.

compare.py --project abseil|protobuf|arrow --cmakeplus <exe> --work <dir> --out <dir>
           --set <name>   which compiler set to run (see SETS)
           [--reps 3] [--trace]
"""
import argparse, hashlib, json, os, re, shutil, statistics, subprocess, sys, tarfile, time
import tomllib, urllib.request, zipfile
from pathlib import Path

WIN = os.name == "nt"
WRAPDB = "https://wrapdb.mesonbuild.com/v2/"
BOOST = os.environ.get("VCPKG_INSTALLATION_ROOT", "C:/vcpkg").replace("\\", "/") + "/installed/x64-windows/include"
RAPIDJSON = "subprojects/rapidjson-1.1.0/include"
PROJECTS = {
    "abseil": dict(
        dir="abseil-cpp-20250814.1", root=".",
        src=WRAPDB + "abseil-cpp_20250814.1-3/get_source/abseil-cpp-20250814.1.tar.gz",
        sha="1692f77d1739bacf3f94337188b78583cf09bab7e420d2dc6c5605a4f86785a1",
        patch="abseil-cpp_20250814.1-3",
        cmake=["-DCMAKE_CXX_STANDARD=17", "-DABSL_BUILD_TESTING=OFF", "-DABSL_PROPAGATE_CXX_STD=ON"],
        meson=["-Ddefault_library=static", "-Dcpp_std=c++17"],
        source="absl/strings/str_cat.cc", header="absl/strings/string_view.h"),
    "protobuf": dict(
        dir="protobuf-3.21.12", root=".",
        src="https://deb.debian.org/debian/pool/main/p/protobuf/protobuf_3.21.12.orig.tar.gz",
        sha="930c2c3b5ecc6c9c12615cf5ad93f1cd6e12d0aba862b572e076259970ac3a53",
        patch="protobuf_3.21.12-5",
        cmake=["-Dprotobuf_BUILD_TESTS=OFF", "-Dprotobuf_WITH_ZLIB=OFF", "-Dprotobuf_MSVC_STATIC_RUNTIME=OFF"],
        meson=["-Ddefault_library=static"] + ([] if WIN else ["-Dcpp_std=c++11"]),
        source="src/google/protobuf/text_format.cc", header="src/google/protobuf/message.h"),
    "arrow": dict(
        dir="apache-arrow-21.0.0", root="cpp",
        src="https://archive.apache.org/dist/arrow/arrow-21.0.0/apache-arrow-21.0.0.tar.gz",
        sha="5d3f8db7e72fb9f65f4785b7a1634522e8d8e9657a445af53d4a34a3849857b5",
        patch=None,  # Arrow ships its own meson.build
        cmake=["-DARROW_BUILD_STATIC=OFF", "-DARROW_BUILD_SHARED=ON", "-DARROW_COMPUTE=ON", "-DARROW_CSV=ON",
               "-DARROW_IPC=ON", "-DARROW_FILESYSTEM=ON", "-DARROW_JSON=ON", "-DARROW_JEMALLOC=OFF",
               "-DARROW_MIMALLOC=OFF", "-DARROW_DEPENDENCY_SOURCE=SYSTEM", "-DARROW_WITH_UTF8PROC=OFF",
               "-DARROW_WITH_RE2=OFF", "-DARROW_USE_CCACHE=OFF", "-DARROW_SIMD_LEVEL=NONE",
               "-DARROW_RUNTIME_SIMD_LEVEL=NONE", "-DARROW_BUILD_UTILITIES=OFF",
               "-DBUILD_WARNING_LEVEL=PRODUCTION"],
        meson=["-Ddefault_library=shared", "-Dcompute=enabled", "-Dcsv=enabled", "-Dfilesystem=enabled",
               "-Djson=enabled", "-Dipc=enabled"],
        source="src/arrow/table.cc", header="src/arrow/array/array_base.h"),
}


def download(url, dest, sha=None):
    if not dest.exists():
        req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
        with urllib.request.urlopen(req) as r:
            dest.write_bytes(r.read())
    if sha and hashlib.sha256(dest.read_bytes()).hexdigest() != sha:
        sys.exit(f"{url}: wrong SHA-256")


def fetch(name, work):
    p = PROJECTS[name]
    src = work / p["dir"]
    if not src.exists():
        dl = work / "dl"
        dl.mkdir(parents=True, exist_ok=True)
        download(p["src"], dl / "src.tgz", p["sha"])
        with tarfile.open(dl / "src.tgz") as t:
            t.extractall(work, filter="fully_trusted" if WIN else "data")
        if p["patch"]:
            download(WRAPDB + p["patch"] + "/get_patch", dl / "patch.zip")
            zipfile.ZipFile(dl / "patch.zip").extractall(work)
        if name == "arrow":  # only its command line tools need gflags; not built here
            f = src / "cpp/src/arrow/meson.build"
            text = f.read_text().replace("dependency('gflags', include_type: 'system')", "disabler()")
            if WIN:  # there is no libdl, and Arrow's meson.build does not name the socket library
                text = text.replace("dl_dep = dependency('dl')", "dl_dep = dependency('dl', required: false)")
                p["meson"] += ["-Dcpp_link_args=ws2_32.lib", f"-Dcpp_args=['/bigobj', '-I{BOOST}']"]  # Arrow's CMake files set /bigobj too
                boost = work / "boost"  # MSVC has no __int128: Arrow uses Boost's headers instead
                boost.mkdir()
                (boost / "BoostConfigVersion.cmake").write_text("set(PACKAGE_VERSION 1.86)\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n")
                (boost / "BoostConfig.cmake").write_text(
                    "foreach(t headers boost)\n  if(NOT TARGET Boost::${t})\n    add_library(Boost::${t} INTERFACE IMPORTED)\n"
                    f"    target_include_directories(Boost::${{t}} INTERFACE {BOOST})\n  endif()\nendforeach()\n"
                    f"set(Boost_FOUND TRUE)\nset(Boost_INCLUDE_DIRS {BOOST})\ninclude_directories({BOOST})\n")
                p["cmake"].append(f"-DBoost_DIR={boost.as_posix()}")
            f.write_text(text)
    return src / p["root"]


def merge_object_libraries(manifest):
    """`import cmake` turns Arrow's OBJECT libraries into static ones, which leaves its shared
    libraries empty. Put their sources into the shared libraries, as Arrow's meson.build does."""
    text = manifest.read_text(encoding="utf-8")
    targets = tomllib.loads(text)["target"]
    head = text[:text.index("\n[target.") + 1]
    out = [head]
    static = lambda n: targets.get(n, {}).get("type") == "static"
    for name, t in targets.items():
        if t["type"] == "static":
            continue
        t = dict(t)
        todo, seen = [d for d in t.get("deps", []) if static(d)], []
        t["deps"] = [d for d in t.get("deps", []) if not static(d)]
        while todo:
            n = todo.pop(0)
            if n in seen:
                continue
            seen.append(n)
            for key in ("sources", "includes", "defines", "compile_options", "link_libraries"):
                have = t.setdefault(key, [])
                have += [v for v in targets[n].get(key, []) if v not in have]
            for d in targets[n].get("deps", []):
                if static(d):
                    todo.append(d)
                elif d not in t["deps"] and d != name:
                    t["deps"].append(d)
        for key, v in t.pop("public", {}).items():
            t.setdefault(key, []).extend(x for x in v if x not in t.get(key, []))
        out.append(f"[target.{name}]\n" + "".join(f"{k} = {json.dumps(v)}\n" for k, v in t.items() if v) + "\n")
    manifest.write_text("".join(out), encoding="utf-8")


KINDS = [("precompiled headers", (".gch", ".pch")), ("compile", (".o", ".obj")),
         ("link", (".exe", ".dll", ".so")), ("archive", (".a", ".lib"))]


def steps(log, since_offset=0):
    """Ninja's log as [start_ms, end_ms, kind, output]; a step with several outputs counts once."""
    found = {}
    for line in log.read_text(errors="replace")[since_offset:].splitlines():
        f = line.split("\t")
        if len(f) != 5:
            continue
        start, end, _, output, cmd = f
        kind = next((k for k, ext in KINDS if output.lower().endswith(ext) or
                     (k == "link" and re.search(r"\.so(\.\d+)*$", output))), None)
        if kind is None and (output.endswith("/protoc") or re.search(r"/protoc-[\d.]+$", output) or output.startswith("protoc")):
            kind = "link"
        old = found.get((start, end, cmd))
        rank = [k for k, _ in KINDS]
        if old is None or (kind and (old[2] is None or rank.index(kind) < rank.index(old[2]))):
            found[(start, end, cmd)] = [int(start), int(end), kind, output]
    return sorted([s, e, k or "other", o] for s, e, k, o in found.values())


class Tool:
    def __init__(self, name, b):
        self.name, self.b = name, b

    def dir(self):
        return self.b.work / f"build-{self.name}"

    def log(self):
        return self.dir() / ".ninja_log"

    def clean(self):
        remove(self.dir())

    def build(self):
        return ["ninja", "-C", str(self.dir()), "-k", "0"]


class CMake(Tool):
    def configure(self, d=None):
        return ["cmake", "-S", str(self.b.src), "-B", str(d or self.dir()), "-G", "Ninja",
                f"-DCMAKE_BUILD_TYPE={self.b.config.capitalize()}", *self.b.p["cmake"], *self.b.rapidjson(),
                *([f"-DCMAKE_CXX_FLAGS=-ftime-trace", "-DCMAKE_C_FLAGS=-ftime-trace"] if self.b.trace else [])]


class Meson(Tool):
    def configure(self):
        return [*self.b.meson, "setup", str(self.dir()), str(self.b.src),
                f"--buildtype={self.b.config}", "-Db_ndebug=if-release", *self.b.p["meson"],
                *(["-Dcpp_args=-ftime-trace", "-Dc_args=-ftime-trace"] if self.b.trace else [])]


class CMakePlus(Tool):
    def dir(self):
        return self.b.src / "out" / self.b.config

    def clean(self):
        remove(self.b.src / "out")
        remove(self.b.src / ".cmakeplus")

    def configure(self):  # what `build` does before it starts the first compiler
        return [self.b.cmakeplus, "-C", str(self.b.src), "graph", "-c", self.b.config]

    def build(self):
        return [self.b.cmakeplus, "-C", str(self.b.src), "build", "-c", self.b.config,
                *(["--time-trace"] if self.b.trace else [])]


def remove(path):
    for _ in range(20):
        shutil.rmtree(path, ignore_errors=True)
        if not path.exists():
            return
        time.sleep(0.5)
    sys.exit(f"cannot remove {path}")


class Bench:
    def __init__(self, a):
        self.p, self.config, self.trace = PROJECTS[a.project], a.config, a.trace
        self.work = Path(a.work).resolve()
        self.work.mkdir(parents=True, exist_ok=True)
        self.cmakeplus = str(Path(a.cmakeplus).resolve())
        self.meson = [sys.executable, "-m", "mesonbuild.mesonmain"]
        self.name, self.src = a.project, fetch(a.project, self.work)
        self.out = Path(a.out).resolve()
        self.out.mkdir(parents=True, exist_ok=True)

    def rapidjson(self):
        return [f"-DRapidJSON_ROOT={(self.src / RAPIDJSON).parent.as_posix()}"] if self.name == "arrow" else []

    def run(self, cmd, log, env=None):
        t = time.perf_counter()
        with open(self.out / log, "w", encoding="utf-8", errors="replace") as f:
            r = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, env=env)
        t = time.perf_counter() - t
        if r.returncode:
            text = (self.out / log).read_text(encoding="utf-8", errors="replace")
            at = max(0, text.find("FAILED") - 200, len(text) - 6000 if "FAILED" not in text else 0)
            print(text[at:at + 6000])
            sys.exit(f"failed ({r.returncode}): {cmd}")
        return round(t, 4)


def main():
    ap = argparse.ArgumentParser()
    for o in ("project", "cmakeplus", "work", "out"):
        ap.add_argument("--" + o, required=True)
    ap.add_argument("--config", default="debug")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--edits", type=int, default=5)
    ap.add_argument("--trace", action="store_true", help="Clang -ftime-trace in every compile")
    ap.add_argument("--family", required=True, help="compiler for all three: gcc, msvc or cmakeplus-clang")
    ap.add_argument("--extra", default="", help="more CMake+ runs: nopch,default")
    a = ap.parse_args()
    b = Bench(a)
    env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=a.family)
    cm, me, cp = CMake("cmake", b), Meson("meson", b), CMakePlus("cmakeplus", b)
    tools = [cm, me, cp]
    result = dict(project=a.project, config=a.config, family=a.family, cpus=os.cpu_count(),
                  system=sys.platform, versions={}, import_s=0, clean={}, edits={}, steps={}, sources={})
    for n, c in (("cmake", ["cmake", "--version"]), ("meson", [*b.meson, "--version"]), ("ninja", ["ninja", "--version"])):
        result["versions"][n] = subprocess.run(c, capture_output=True, text=True).stdout.splitlines()[0]

    # Meson first: its first configure downloads RapidJSON, which CMake then uses too.
    b.run(me.configure(), "warmup-meson.log", env)
    if a.project == "arrow":  # RapidJSON 1.1.0 assigns to a const member here; newer Clangs refuse that
        doc = b.src / RAPIDJSON / "rapidjson/document.h"
        lines = doc.read_text().splitlines(keepends=True)
        doc.write_text("".join(l for l in lines if "operator=(const GenericStringRef& rhs)" not in l))
    kept = b.work / "cmake-for-import"  # the manifest uses the headers that CMake generated here
    remove(kept)
    traced, b.trace = b.trace, False
    b.run(cm.configure(kept), "warmup-cmake.log", env)
    b.trace = traced
    result["import_s"] = b.run([b.cmakeplus, "-C", str(b.src), "import", "cmake", str(kept), "--force"], "import.log", env)
    manifest = b.src / "cmakeplus.toml"
    if a.project == "arrow":
        merge_object_libraries(manifest)
    original = manifest.read_text(encoding="utf-8")
    shutil.copy(manifest, b.out / "cmakeplus.toml")
    result["versions"]["toolchain"] = subprocess.run(
        [b.cmakeplus, "-C", str(b.src), "doctor"], capture_output=True, text=True, env=env).stdout.split("selected", 1)[-1].splitlines()[0].strip()

    variants = [(t.name, t, env, original) for t in tools]
    if "nopch" in a.extra:
        variants.append(("cmakeplus-nopch", cp, env,
                         original.replace("std_pch = true", "std_pch = false").replace("project_pch = true", "project_pch = false")))
    if "default" in a.extra:
        variants.append(("cmakeplus-default", cp, dict(env, CMAKEPLUS_TOOLCHAIN="cmakeplus-clang"), original))

    def clean_build(name, tool, tenv, text, rep):
        manifest.write_text(text, encoding="utf-8")
        tool.clean()
        c = b.run(tool.configure(), f"{name}-configure.log", tenv)
        t = b.run(tool.build(), f"{name}-build.log", tenv)
        s = steps(tool.log())
        result["clean"].setdefault(name, []).append(dict(configure=c, build=t))
        result["steps"].setdefault(name, []).append(s)
        kinds = {}
        for x in s:
            kinds[x[2]] = kinds.get(x[2], 0) + (x[1] - x[0]) / 1000
        print(name, rep, "configure", c, "build", t, {k: round(v, 1) for k, v in kinds.items()}, "steps", len(s), flush=True)

    for rep in range(a.reps):
        # Rotate, so that no tool always runs first; the three main tools of the last round stay built.
        k = (rep + 1) % len(tools)
        extra = variants[len(tools):] if rep < 2 else []
        for v in variants[k:len(tools)] + variants[:k] + extra:
            clean_build(*v, rep)
        manifest.write_text(original, encoding="utf-8")
        save(b, result)
    if a.trace:
        collect_traces(b, tools, result)

    # Edits, with all three trees built.
    def rebuild(what, rep):
        for t in tools[rep % 3:] + tools[:rep % 3]:
            result["edits"].setdefault(what, {}).setdefault(t.name, []).append(b.run(t.build(), f"{t.name}-{what}.log", env))
    if a.edits:
        rebuild("settle", 0)
        for r in range(a.edits):
            rebuild("noop", r)
        for what, file in (("source", b.p["source"]), ("header", b.p["header"])):
            f = b.src / file
            old = f.read_bytes()
            for r in range(a.edits if what == "source" else min(a.edits, 1 if a.project == "arrow" else 2)):
                body = f"inline int bench_edit_{r}() {{ return {r}; }}\n" if what == "header" else f"int bench_edit_{r}() {{ return {r}; }}\n"
                text = old
                if what == "header":  # before the include guard ends
                    at = old.rfind(b"#endif")
                    text = old[:at] + body.encode() + old[at:] if at > 0 else old + body.encode()
                else:
                    text = old + b"\n" + body.encode()
                f.write_bytes(text)
                time.sleep(1.5)  # Windows link stamps have whole seconds
                rebuild(what, r)
            f.write_bytes(old)
        for what, by in result["edits"].items():
            print(what, {k: (round(statistics.median(v), 3), v) for k, v in by.items()})
    save(b, result)


def collect_traces(b, tools, result):
    """Per compile: where the time inside Clang went, in milliseconds."""
    for t in tools:
        rows = {}
        for f in t.dir().rglob("*.json"):
            try:
                ev = json.loads(f.read_text(errors="replace"))["traceEvents"]
            except (ValueError, KeyError, TypeError):
                continue
            tot = {e["name"][6:]: e["dur"] / 1000 for e in ev if e.get("ph") == "X" and e["name"].startswith("Total ")}
            if "ExecuteCompiler" in tot:
                rows[f.relative_to(t.dir()).as_posix()] = {k: round(v, 2) for k, v in tot.items() if v >= 1}
        result.setdefault("traces", {})[t.name] = rows
        print(t.name, len(rows), "traces")


def save(b, result):
    (b.out / "result.json").write_text(json.dumps(result))


if __name__ == "__main__":
    main()
