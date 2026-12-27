"""Full builds of one project with several exes, toolchains and settings, taking turns."""
import os, shutil, statistics, subprocess, sys, time
from pathlib import Path
sys.path.insert(0, os.path.dirname(__file__))
import compare
project, config, reps = sys.argv[1], sys.argv[2], int(sys.argv[3])
new, old = str(Path("new/cmakeplus.exe").resolve()), str(Path("old/cmakeplus.exe").resolve())
work = Path("C:/w"); work.mkdir(exist_ok=True)
src = compare.fetch(project, work); p = compare.PROJECTS[project]; cm = work / "cm"
def sh(cmd, env=None, show=3000):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", env=env)
    if r.returncode: print("FAILED", cmd, r.stdout[:show], r.stdout[-show:], flush=True)
    return r
sh(["cmake", "-S", str(src), "-B", str(cm), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=" + config.capitalize(), *p["cmake"]])
if project == "protobuf":  # .rc files are not supported
    pass
sh([new, "-C", str(src), "import", "cmake", str(cm), "--force"])
man = src / "cmakeplus.toml"; text = man.read_text(encoding="utf-8")
print(text[:700])
off = text; on = "\n".join(l for l in text.splitlines() if not l.startswith("conformance")) + "\n"
assert off != on
def two(t): return t.replace("[configs.debug]", "[configs.debug]\ncompile_options = [\"/Zc:twoPhase-\"]", 1).replace("[configs.release]", "[configs.release]\ncompile_options = [\"/Zc:twoPhase-\"]", 1)
V = {}
for tc in os.environ.get("TCS", "msvc cmakeplus-clang").split():
    V[f"{tc} old strict"] = (old, tc, on, {})
    V[f"{tc} old relaxed"] = (old, tc, off, {})
    if tc == "msvc":
        V[f"{tc} old strict nopch"] = (old, tc, on.replace("_pch = true", "_pch = false"), {})
        V[f"{tc} old relaxed nopch"] = (old, tc, off.replace("_pch = true", "_pch = false"), {})
    else:
        for c in ("200000", "60000", "0"):
            V[f"{tc} chained relaxed {c}"] = (new, tc, off, {"X_USECOST": c})
        V[f"{tc} chained strict 0"] = (new, tc, on, {"X_USECOST": "0"})
res, bad = {}, set()
for r in range(reps + 1):
    ks = list(V); ks = ks[r % len(ks):] + ks[:r % len(ks)]
    for k in ks:
        if k in bad: continue
        exe, tc, t, extra = V[k]
        man.write_text(t, encoding="utf-8"); shutil.rmtree(src / "out", ignore_errors=True)
        if (src / "out").exists(): time.sleep(1); shutil.rmtree(src / "out")
        s = time.perf_counter()
        x = sh([exe, "-C", str(src), "build", "-c", config], env=dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc, **extra))
        s = time.perf_counter() - s
        if x.returncode: bad.add(k)
        if r == 0: print(k, "warm-up", round(s, 2), "pchs", len(list((src / "out" / config / "pch").glob("*"))) if (src / "out" / config / "pch").exists() else 0, "unsafe", (src / "out" / config / "pch-unsafe.txt").exists(), flush=True)
        else: res.setdefault(k, []).append(s)
for k, v in res.items(): print(f"RES {project} {config} {k:42} median {statistics.median(v):6.2f} min {min(v):6.2f} {[round(x,2) for x in v]}")
