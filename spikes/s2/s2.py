"""Spike S2: resolve vcpkg packages to compile/link flags via a one-shot CMake probe,
then build each consumer with raw cl/link (no CMake) and run it.

Stages (run in order):
  python s2.py env                         capture the MSVC environment (cached)
  python s2.py install  --triplet T        vcpkg manifest install of the corpus
  python s2.py probe    --triplet T --mode heuristic|hinted
  python s2.py consume  --triplet T --mode ...   raw cl/link + run, and CMake parity build
  python s2.py report                      write results markdown

Design under test: docs/assessment/09-vcpkg-integration.md section 9.6.
"""
from __future__ import annotations

import argparse
import concurrent.futures as cf
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
RESULTS = HERE / "results"
VCPKG_ROOT = Path(os.environ.get("VCPKG_ROOT", r"C:\vcpkg"))
VS_ROOT = Path(r"C:\Program Files\Microsoft Visual Studio\18\Community")
VCVARS = VS_ROOT / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat"
CONFIGS = ["Debug", "Release"]
# Libraries Visual Studio and CMake add to every Windows link by default.
DEFAULT_LIBS = ["kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib", "shell32.lib",
                "ole32.lib", "oleaut32.lib", "uuid.lib", "comdlg32.lib", "advapi32.lib"]


def load_ports() -> dict:
    with open(HERE / "ports.toml", "rb") as f:
        return tomllib.load(f)["ports"]


def run(cmd, *, env=None, cwd=None, log: Path | None = None, timeout=None) -> tuple[int, str, float]:
    if env is not None and isinstance(cmd, list):
        exe = shutil.which(cmd[0], path=env.get("PATH"))
        if exe:
            cmd = [exe, *cmd[1:]]
    t0 = time.perf_counter()
    p = subprocess.run(cmd, env=env, cwd=cwd, capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=timeout)
    dt = time.perf_counter() - t0
    out = (p.stdout or "") + (p.stderr or "")
    if log:
        log.parent.mkdir(parents=True, exist_ok=True)
        log.write_text(f"$ {cmd if isinstance(cmd, str) else subprocess.list2cmdline(cmd)}\n{out}",
                       encoding="utf-8")
    return p.returncode, out, dt


# ---------------------------------------------------------------- env
def msvc_env() -> dict:
    cache = WORK / "msvc_env.json"
    if cache.exists():
        return json.loads(cache.read_text())["env"]
    cmd = f'cmd /d /s /c ""{VCVARS}" x64 >nul && set"'
    t0 = time.perf_counter()
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    dt = time.perf_counter() - t0
    if p.returncode != 0:
        sys.exit(f"vcvarsall failed:\n{p.stdout}{p.stderr}")
    env = {}
    for line in p.stdout.splitlines():
        k, sep, v = line.partition("=")
        if sep and k:
            env[k] = v
    WORK.mkdir(parents=True, exist_ok=True)
    cache.write_text(json.dumps({"capture_seconds": dt, "env": env}, indent=1))
    print(f"captured MSVC env in {dt:.2f}s (VCToolsVersion={env.get('VCToolsVersion')})")
    return env


def build_env() -> dict:
    """os.environ overlaid with the captured MSVC env; Windows env keys are case-insensitive,
    so normalize to upper case to avoid duplicate PATH/Path entries."""
    env = {k.upper(): v for k, v in os.environ.items()}
    env.update({k.upper(): v for k, v in msvc_env().items()})
    return env


# ---------------------------------------------------------------- install
def baseline_sha() -> str:
    return subprocess.check_output(["git", "-C", str(VCPKG_ROOT), "rev-parse", "HEAD"], text=True).strip()


def cmd_install(triplet: str) -> None:
    ports = load_ports()
    tdir = WORK / triplet
    tdir.mkdir(parents=True, exist_ok=True)
    manifest = {"name": "s2-corpus", "version-string": "0",
                "builtin-baseline": baseline_sha(), "dependencies": sorted(ports)}
    (tdir / "vcpkg.json").write_text(json.dumps(manifest, indent=2))
    cmd = [str(VCPKG_ROOT / "vcpkg.exe"), "install",
           f"--x-manifest-root={tdir}", f"--x-install-root={tdir / 'installed'}",
           f"--triplet={triplet}", f"--x-buildtrees-root={WORK / 'buildtrees'}",
           f"--x-packages-root={WORK / 'packages'}", "--clean-after-build", "--keep-going"]
    rc, out, dt = run(cmd, log=tdir / "install.log")
    meta = {"rc": rc, "seconds": dt, "baseline": manifest["builtin-baseline"]}
    (tdir / "install.json").write_text(json.dumps(meta, indent=1))
    print(f"vcpkg install {triplet}: rc={rc} in {dt/60:.1f} min (log: {tdir / 'install.log'})")


# ---------------------------------------------------------------- probe
def usage_blocks(text: str) -> list[list[str]]:
    """Split a usage file into alternative blocks of CMake commands. Commands are found with
    balanced parentheses (they can span lines); any prose or comment between two commands
    starts a new block (e.g. "# Or use the header-only version", "or the generated configs")."""
    cmds = []
    for m in re.finditer(r"\b(find_package|find_path|target_link_libraries|"
                         r"target_include_directories|target_compile_definitions)\s*\(", text):
        depth, i = 0, m.end() - 1
        while i < len(text):
            depth += {"(": 1, ")": -1}.get(text[i], 0)
            if depth == 0:
                break
            i += 1
        cmds.append((m.start(), i + 1, text[m.start():i + 1]))
    blocks, cur, last_end = [], [], None
    for a, b, c in cmds:
        gap = text[last_end:a] if last_end is not None else ""
        if cur and re.search(r"\S", gap):
            blocks.append(cur)
            cur = []
        cur.append(c)
        last_end = b
    if cur:
        blocks.append(cur)
    return [b for b in blocks if any(c.startswith("target_") for c in b)]


def heuristic_snippet(installed: Path, port: str) -> tuple[str, str]:
    """Derive CMake consumption lines from the port's usage file, else its config files.
    Returns (method, cmake lines using @T@ as the target name). Usage alternatives are tried
    in order at configure time; the first block whose plain targets all exist wins."""
    usage = installed / "share" / port / "usage"
    if usage.exists():
        blocks = usage_blocks(usage.read_text(encoding="utf-8", errors="replace"))
        if blocks:
            out = ["set(_s2_done FALSE)"]
            for n, block in enumerate(blocks):
                finds = [re.sub(r"\bREQUIRED\b", "", c) for c in block if c.startswith("find_")]
                uses = [re.sub(r"\(\s*main\b", "(@T@", c, count=1) for c in block if c.startswith("target_")]
                plain = sorted({t for c in uses if c.startswith("target_link_libraries")
                                for t in re.findall(r"(?<![<:,$\w])([A-Za-z0-9_.+-]+::[A-Za-z0-9_.+:-]+)", c)})
                out += ["if(NOT _s2_done)", *finds, "  set(_ok TRUE)",
                        f"  foreach(_x IN ITEMS {' '.join(plain)})",
                        "    if(NOT TARGET ${_x})", "      set(_ok FALSE)", "    endif()", "  endforeach()",
                        "  if(_ok)", *uses, f'    message(STATUS "S2-BLOCK @T@ {n}")',
                        "    set(_s2_done TRUE)", "  endif()", "endif()"]
            out += ["if(NOT _s2_done)", '  message(STATUS "S2-NO-BLOCK @T@")', "endif()"]
            return "usage", "\n".join(out)
    # Fallback: find_package every exported config, link every imported library target it creates.
    out = []
    cfgs = port_config_files(installed, port)
    for c in cfgs:
        name = re.sub(r"(Config|-config)\.cmake$", "", c.name)
        out.append(f"""get_directory_property(_before IMPORTED_TARGETS)
find_package({name} CONFIG REQUIRED)
get_directory_property(_after IMPORTED_TARGETS)
foreach(_t IN LISTS _after)
  if(NOT _t IN_LIST _before)
    get_target_property(_ty ${{_t}} TYPE)
    get_target_property(_dep ${{_t}} DEPRECATION)
    if(_ty MATCHES "LIBRARY" AND NOT _dep AND NOT _t MATCHES "([Mm]ain|WithMain)$")
      target_link_libraries(@T@ PRIVATE ${{_t}})
    endif()
  endif()
endforeach()""")
    if out:
        return "config-scan", "\n".join(out)
    return "none", ""


S2_LINK_FN = r"""
function(s2_link tgt)
  set(_args ${ARGN})
  list(LENGTH _args _n)
  set(_i 0)
  while(_i LESS _n)
    list(GET _args ${_i} _x)
    math(EXPR _i "${_i} + 1")
    if(_x MATCHES "^(PRIVATE|PUBLIC|INTERFACE)$")
      continue()
    endif()
    if(_x MATCHES "^(debug|optimized|general)$")
      list(GET _args ${_i} _y)
      math(EXPR _i "${_i} + 1")
      target_link_libraries(${tgt} PRIVATE ${_x} ${_y})
      continue()
    endif()
    if(_x MATCHES "::" AND NOT _x MATCHES "^\\$<" AND NOT TARGET ${_x})
      message(STATUS "S2-MISSING-TARGET ${tgt} ${_x}")
      continue()
    endif()
    target_link_libraries(${tgt} PRIVATE ${_x})
  endwhile()
endfunction()
"""


def port_config_files(installed: Path, port: str) -> list[Path]:
    """Config files a port installed, from vcpkg's per-port file list (config dirs often
    differ from the port name: magic_enum, unofficial-sqlite3, boost_container, ...)."""
    info = installed.parent / "vcpkg" / "info"
    triplet = installed.name
    lists = list(info.glob(f"{port}_*_{triplet}.list"))
    files = []
    for lst in lists:
        for rel in lst.read_text().splitlines():
            if re.search(r"/share/[^/]+/[^/]*(Config|-config)\.cmake$", rel):
                files.append(installed.parent / rel)
    return sorted(set(files))


def consumer_source(spec: dict) -> str:
    lines = ['#include <cstdio>']
    if spec.get("pre"):
        lines.append(spec["pre"])
    lines += [f"#include <{h}>" for h in spec["include"]]
    lines += spec.get("extra_include_lines", [])
    lines += ["static int probe() {", "  " + spec["body"], "}",
              'int main() { int r = probe(); if (r == 0) std::puts("ok"); return r; }']
    return "\n".join(lines) + "\n"


def safe(port: str) -> str:
    return re.sub(r"[^A-Za-z0-9_]", "_", port)


def cmd_probe(triplet: str, mode: str) -> None:
    ports = load_ports()
    env = build_env()
    tdir = WORK / triplet
    installed = tdir / "installed" / triplet
    src = tdir / f"probe-{mode}"
    bld = tdir / f"probe-{mode}-build"
    shutil.rmtree(src, ignore_errors=True)
    shutil.rmtree(bld, ignore_errors=True)
    (src / "consumers").mkdir(parents=True)
    (src / "baseline.cpp").write_text("int main() { return 0; }\n")
    methods, active = {}, []
    for port, spec in ports.items():
        if not (installed / "share" / port).exists():
            methods[port] = ("not-installed", "")
            continue
        if mode == "hinted" and spec.get("cmake"):
            method, snippet = "hint", spec["cmake"]
        else:
            method, snippet = heuristic_snippet(installed, port)
        methods[port] = (method, snippet)
        if method == "none":
            continue
        (src / "consumers" / f"{safe(port)}.cpp").write_text(consumer_source(spec))
        active.append(port)

    excluded: dict[str, str] = {}
    attempts = []
    while True:
        root = ["cmake_minimum_required(VERSION 3.25)", "project(s2_probe LANGUAGES C CXX)",
                "set(CMAKE_CXX_STANDARD 20)", "add_executable(probe_baseline baseline.cpp)", S2_LINK_FN]
        for port in active:
            if port in excluded:
                continue
            s = safe(port)
            d = src / f"p_{s}"
            d.mkdir(exist_ok=True)
            t = f"probe_{s}"
            body = [f"add_executable({t} ../consumers/{s}.cpp)",
                    methods[port][1].replace("@T@", t),
                    f'file(GENERATE OUTPUT "${{CMAKE_BINARY_DIR}}/dlls/{s}-$<CONFIG>.txt" '
                    f'CONTENT "$<JOIN:$<TARGET_RUNTIME_DLLS:{t}>,\\n>")']
            (d / "CMakeLists.txt").write_text("\n".join(body) + "\n")
            root.append(f"add_subdirectory(p_{s})")
        (src / "CMakeLists.txt").write_text("\n".join(root) + "\n")
        shutil.rmtree(bld, ignore_errors=True)
        q = bld / ".cmake" / "api" / "v1" / "query"
        q.mkdir(parents=True)
        (q / "codemodel-v2").touch()
        cmd = ["cmake", "-S", str(src), "-B", str(bld), "-G", "Ninja Multi-Config",
               "-DCMAKE_CONFIGURATION_TYPES=Debug;Release",
               f"-DCMAKE_TOOLCHAIN_FILE={VCPKG_ROOT / 'scripts' / 'buildsystems' / 'vcpkg.cmake'}",
               "-DVCPKG_MANIFEST_MODE=OFF", f"-DVCPKG_INSTALLED_DIR={tdir / 'installed'}",
               f"-DVCPKG_TARGET_TRIPLET={triplet}", "-DCMAKE_C_COMPILER=cl", "-DCMAKE_CXX_COMPILER=cl"]
        rc, out, dt = run(cmd, env=env, log=bld.parent / f"probe-{mode}-configure-{len(attempts)}.log")
        attempts.append({"rc": rc, "seconds": dt, "excluded_so_far": len(excluded)})
        if rc == 0:
            break
        bad = {m.group(1) for m in re.finditer(r"CMake Error at p_([A-Za-z0-9_]+)[/\\]", out)}
        newly = [p for p in active if safe(p) in bad and p not in excluded]
        if not newly:
            sys.exit(f"probe configure failed and no port could be blamed; see logs in {bld.parent}")
        for p in newly:
            m = re.search(r"CMake Error at p_" + re.escape(safe(p)) + r"[/\\].*?(?=\n\n\S|\Z)", out, re.S)
            excluded[p] = (m.group(0) if m else "configure error")[:1500]
        print(f"configure attempt {len(attempts)} failed ({dt:.1f}s); excluding {newly}, retrying")

    usage = parse_codemodel(bld, [p for p in active if p not in excluded])
    result = {"mode": mode, "triplet": triplet, "attempts": attempts,
              "methods": {p: m for p, (m, _) in methods.items()},
              "excluded": excluded, "usage": usage, "probe_dir": str(src), "build_dir": str(bld)}
    RESULTS.mkdir(exist_ok=True)
    (RESULTS / f"probe-{triplet}-{mode}.json").write_text(json.dumps(result, indent=1))
    ok_t = sum(a["seconds"] for a in attempts)
    print(f"probe {triplet}/{mode}: {len(usage)} resolved, {len(excluded)} excluded, "
          f"{sum(1 for m, _ in methods.values() if m in ('none', 'not-installed'))} unresolvable; "
          f"configure time {ok_t:.1f}s over {len(attempts)} attempt(s)")


def split_fragment(frag: str) -> list[str]:
    return shlex.split(frag, posix=False)


def parse_codemodel(bld: Path, ports: list[str]) -> dict:
    reply = bld / ".cmake" / "api" / "v1" / "reply"
    index = json.loads(sorted(reply.glob("index-*.json"))[-1].read_text())
    cm_file = next(r["jsonFile"] for r in index["objects"] if r["kind"] == "codemodel")
    cm = json.loads((reply / cm_file).read_text())
    per_cfg = {}
    for cfg in cm["configurations"]:
        targets = {}
        for t in cfg["targets"]:
            targets[t["name"]] = json.loads((reply / t["jsonFile"]).read_text())
        per_cfg[cfg["name"]] = targets

    def extract(tj):
        cg = next((g for g in tj.get("compileGroups", []) if g["language"] == "CXX"), {})
        return {
            "includes": [(i["path"], bool(i.get("isSystem"))) for i in cg.get("includes", [])],
            "defines": [d["define"] for d in cg.get("defines", [])],
            "compile_tokens": [tok for f in cg.get("compileCommandFragments", [])
                               for tok in split_fragment(f["fragment"])],
            "link": [(f["role"], f["fragment"]) for f in tj.get("link", {}).get("commandFragments", [])],
        }

    out = {}
    for port in ports:
        t = f"probe_{safe(port)}"
        out[port] = {}
        for cfg, targets in per_cfg.items():
            if t not in targets:
                continue
            u = extract(targets[t])
            b = extract(targets["probe_baseline"])
            u["compile_tokens"] = [x for x in u["compile_tokens"] if x not in b["compile_tokens"]]
            u["defines"] = [x for x in u["defines"] if x not in b["defines"]]
            u["link_flags"] = [x for r, f in u["link"] if r == "flags" for x in split_fragment(f)
                               if x not in {y for r2, f2 in b["link"] if r2 == "flags" for y in split_fragment(f2)}]
            u["libraries"] = [x.strip('"') for r, f in u["link"] if r == "libraries"
                              for x in split_fragment(f)]
            u["library_paths"] = [f.strip() for r, f in u["link"] if r == "libraryPath"]
            dll_list = bld / "dlls" / f"{safe(port)}-{cfg}.txt"
            u["runtime_dlls"] = [l for l in dll_list.read_text().splitlines() if l] if dll_list.exists() else []
            del u["link"]
            out[port][cfg] = u
    return out


# ---------------------------------------------------------------- consume
CFG_FLAGS = {"Debug": ["/Od", "/MDd", "/D_DEBUG", "/RTC1", "/Z7"],
             "Release": ["/O2", "/MD", "/DNDEBUG"]}


IMPORT_SCAN = True


def deploy_imports(exe: Path, bindir: Path, outdir: Path, env: dict) -> int:
    """Copy every DLL the binary imports (transitively) that exists in the triplet's bin dir,
    as vcpkg's applocal step does. Needed because find-module packages (FindZLIB, ...) create
    UNKNOWN IMPORTED targets that $<TARGET_RUNTIME_DLLS> cannot see."""
    seen, todo, copied = set(), [exe], 0
    while todo:
        f = todo.pop()
        rc, out, _ = run(["dumpbin", "/nologo", "/dependents", str(f)], env=env)
        for name in re.findall(r"^\s+(\S+\.dll)\s*$", out, re.M | re.I):
            key = name.lower()
            if key in seen:
                continue
            seen.add(key)
            cand = bindir / name
            if cand.exists():
                dst = outdir / name
                if not dst.exists():
                    shutil.copy2(cand, dst)
                    copied += 1
                todo.append(dst)
    return copied


def raw_build(port: str, cfg: str, u: dict, src_cpp: Path, outdir: Path, env: dict,
              bindir: Path) -> dict:
    shutil.rmtree(outdir, ignore_errors=True)
    outdir.mkdir(parents=True, exist_ok=True)
    res = {"compile": None, "link": None, "run": None}
    cl = ["cl", "/nologo", "/c", "/EHsc", "/std:c++20", "/permissive-", "/utf-8", "/W0",
          "/DWIN32", "/D_WINDOWS", *CFG_FLAGS[cfg]]
    cl += [f"/D{d}" for d in u["defines"]]
    for path, system in u["includes"]:
        cl += ["/external:I", path, "/external:W0"] if system else [f"/I{path}"]
    # Package-provided compile options (e.g. /utf-8, /Zc:__cplusplus); drop config flags CMake adds.
    cl += [t for t in u["compile_tokens"] if t not in ("/utf-8",)]
    obj = outdir / "consumer.obj"
    cl += [f"/Fo{obj}", str(src_cpp)]
    rc, out, _ = run(cl, env=env, cwd=outdir, log=outdir / "compile.log")
    res["compile"] = rc == 0
    if rc != 0:
        res["error"] = tail(out)
        return res
    exe = outdir / "consumer.exe"
    libs = list(dict.fromkeys(u["libraries"]))
    link = ["link", "/nologo", f"/OUT:{exe}", "/SUBSYSTEM:CONSOLE", "/MACHINE:X64",
            "/DEBUG" if cfg == "Debug" else "/INCREMENTAL:NO", str(obj)]
    link += [f"/LIBPATH:{p}" for p in u["library_paths"]]
    link += [l for l in libs] + DEFAULT_LIBS
    rc, out, _ = run(link, env=env, cwd=outdir, log=outdir / "link.log")
    res["link"] = rc == 0
    if rc != 0:
        res["error"] = tail(out)
        return res
    for dll in u["runtime_dlls"]:
        shutil.copy2(dll, outdir)
    res["dlls_from_probe"] = len(u["runtime_dlls"])
    res["dlls_from_import_scan"] = deploy_imports(exe, bindir, outdir, env) if IMPORT_SCAN else 0
    try:
        rc, out, _ = run([str(exe)], cwd=outdir, timeout=30)
        res["run"] = rc == 0 and "ok" in out
        if not res["run"]:
            res["error"] = f"exit {rc:#x}: {tail(out)}"
    except subprocess.TimeoutExpired:
        res["run"] = False
        res["error"] = "timeout"
    return res


CMAKE_LOCK = __import__("threading").Lock()


def cmake_build(bld: Path, port: str, cfg: str, env: dict) -> dict:
    t = f"probe_{safe(port)}"
    with CMAKE_LOCK:  # concurrent builds in one build tree race on Ninja's state
        rc, out, _ = run(["cmake", "--build", str(bld), "--config", cfg, "--target", t],
                         env=env, log=bld / "parity" / f"{safe(port)}-{cfg}.log")
    if rc != 0:
        return {"build": False, "run": None, "error": tail(out)}
    exe = next((bld / f"p_{safe(port)}" / cfg).glob(f"{t}.exe"), None)
    if exe is None:
        return {"build": True, "run": False, "error": "exe not found"}
    try:
        rc, out, _ = run([str(exe)], cwd=exe.parent, timeout=30)
    except subprocess.TimeoutExpired:
        return {"build": True, "run": False, "error": "timeout"}
    return {"build": True, "run": rc == 0 and "ok" in out, "error": None if rc == 0 else tail(out)}


def tail(s: str, n: int = 12) -> str:
    return "\n".join(s.strip().splitlines()[-n:])


def cmd_consume(triplet: str, mode: str, jobs: int) -> None:
    probe = json.loads((RESULTS / f"probe-{triplet}-{mode}.json").read_text())
    env = build_env()
    src = Path(probe["probe_dir"])
    bld = Path(probe["build_dir"])
    tasks = [(p, cfg) for p, per in probe["usage"].items() for cfg in per]
    out: dict = {}

    def one(p, cfg):
        u = probe["usage"][p][cfg]
        raw = raw_build(p, cfg, u, src / "consumers" / f"{safe(p)}.cpp",
                        WORK / triplet / f"raw-{mode}" / safe(p) / cfg, env,
                        WORK / triplet / "installed" / triplet / ("debug/bin" if cfg == "Debug" else "bin"))
        return p, cfg, raw, cmake_build(bld, p, cfg, env)

    with cf.ThreadPoolExecutor(jobs) as ex:
        for p, cfg, raw, par in ex.map(lambda a: one(*a), tasks):
            out.setdefault(p, {})[cfg] = {"raw": raw, "cmake": par}
            status = "OK " if raw["run"] else "FAIL"
            print(f"{status} {p:18s} {cfg:7s} raw={raw} cmake={par.get('run')}"[:160])
    suffix = "" if IMPORT_SCAN else "-noscan"
    (RESULTS / f"consume-{triplet}-{mode}{suffix}.json").write_text(json.dumps(out, indent=1))


# ---------------------------------------------------------------- report
def cmd_report() -> None:
    ports = load_ports()
    rows, summary = [], []
    for probe_f in sorted(RESULTS.glob("probe-*.json")):
        probe = json.loads(probe_f.read_text())
        triplet, mode = probe["triplet"], probe["mode"]
        cons_f = RESULTS / f"consume-{triplet}-{mode}.json"
        cons = json.loads(cons_f.read_text()) if cons_f.exists() else {}
        passed = 0
        for port in ports:
            method = probe["methods"].get(port, "?")
            if port in probe["excluded"]:
                verdict, detail = "probe-fail", first_line(probe["excluded"][port])
            elif port in cons:
                r = cons[port]
                ok = all(r[c]["raw"]["run"] for c in r) and len(r) == 2
                cm = all(r[c]["cmake"].get("run") for c in r)
                verdict = "PASS" if ok else ("FAIL (cmake also fails)" if not cm else "FAIL")
                errs = [r[c]["raw"].get("error") for c in r if r[c]["raw"].get("error")]
                detail = first_line(errs[0]) if errs else ""
                passed += ok
            elif method in ("none", "not-installed"):
                verdict, detail = method, ""
            else:
                verdict, detail = "no result", ""
            rows.append((triplet, mode, port, method, verdict, detail))
        summary.append((triplet, mode, passed, len(ports),
                        sum(a["seconds"] for a in probe["attempts"]), len(probe["attempts"])))
    lines = ["| Triplet | Mode | Passed (raw build runs, Debug + Release) | Probe configure time | Configure attempts |",
             "|---|---|---|---|---|"]
    lines += [f"| {t} | {m} | **{p}/{n}** | {s:.1f} s | {a} |" for t, m, p, n, s, a in summary]
    lines += ["", "| Triplet | Mode | Port | Resolution method | Verdict | Detail |", "|---|---|---|---|---|---|"]
    lines += [f"| {t} | {m} | {p} | {me} | {v} | {d.replace('|', '/')[:140]} |" for t, m, p, me, v, d in rows]
    (RESULTS / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines[:2 + len(summary)]))


def first_line(s: str) -> str:
    for l in (s or "").splitlines():
        if "error" in l.lower():
            return l.strip()
    return (s or "").strip().splitlines()[0] if s else ""


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("stage", choices=["env", "install", "probe", "consume", "report"])
    ap.add_argument("--triplet", default="x64-windows-static-md")
    ap.add_argument("--mode", default="heuristic", choices=["heuristic", "hinted"])
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--no-import-scan", action="store_true")
    a = ap.parse_args()
    global IMPORT_SCAN
    IMPORT_SCAN = not a.no_import_scan
    if a.stage == "env":
        msvc_env()
    elif a.stage == "install":
        cmd_install(a.triplet)
    elif a.stage == "probe":
        cmd_probe(a.triplet, a.mode)
    elif a.stage == "consume":
        cmd_consume(a.triplet, a.mode, a.jobs)
    else:
        cmd_report()


if __name__ == "__main__":
    main()
