"""Full builds of one project with the old and the new exe, taking turns."""
import os, shutil, statistics, subprocess, sys, time
from pathlib import Path
sys.path.insert(0, os.path.dirname(__file__))
import compare
project, config, reps = sys.argv[1], sys.argv[2], int(sys.argv[3])
new, old = str(Path("new/cmakeplus.exe").resolve()), str(Path("old/cmakeplus.exe").resolve())
work = Path("C:/w"); work.mkdir(exist_ok=True)
src = compare.fetch(project, work); p = compare.PROJECTS[project]; cm = work / "cm"
def sh(cmd, env=None):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", env=env)
    if r.returncode: print("FAILED", cmd, r.stdout[:3000], r.stdout[-3000:], flush=True)
    return r
sh(["cmake", "-S", str(src), "-B", str(cm), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=" + config.capitalize(), *p["cmake"]])
man = src / "cmakeplus.toml"
T = {}
for n, e in (("old", old), ("new", new)):
    sh([e, "-C", str(src), "import", "cmake", str(cm), "--force"]); T[n] = man.read_text(encoding="utf-8")
print([l for l in T["new"].splitlines() if l.startswith("conformance")])
T["old relaxed"] = T["new"].replace('"clang-cl"', "false")
V = {}
for tc in ("msvc", "cmakeplus-clang"):
    V[tc + " old"] = (old, tc, T["old"], 1)
    V[tc + " new clean cache"] = (new, tc, T["new"], 1)
    V[tc + " new"] = (new, tc, T["new"], 0)
V["msvc old relaxed"] = (old, "msvc", T["old relaxed"], 1)
V["msvc new nopch"] = (new, "msvc", T["new"].replace("_pch = true", "_pch = false"), 0)
V["msvc old relaxed nopch"] = (old, "msvc", T["old relaxed"].replace("_pch = true", "_pch = false"), 0)
res, bad = {}, set()
for r in range(reps + 1):
    ks = list(V); ks = ks[r % len(ks):] + ks[:r % len(ks)]
    for k in ks:
        if k in bad: continue
        exe, tc, t, fresh = V[k]
        man.write_text(t, encoding="utf-8"); shutil.rmtree(src / "out", ignore_errors=True)
        if (src / "out").exists(): time.sleep(1); shutil.rmtree(src / "out")
        env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc, CMAKEPLUS_CACHE_DIR=str(work / ("cache-" + ("fresh" if fresh else k.replace(" ", "")))))
        if fresh: shutil.rmtree(env["CMAKEPLUS_CACHE_DIR"], ignore_errors=True)
        s = time.perf_counter(); x = sh([exe, "-C", str(src), "build", "-c", config], env=env); s = time.perf_counter() - s
        if x.returncode: bad.add(k)
        out = src / "out" / config
        if r == 0:
            print(k, "warm-up", round(s, 2), "pchs", len(list((out / "pch").glob("*"))), "unsafe", (out / "pch-unsafe.txt").exists(), flush=True)
            if k == "msvc new": print(x.stdout[-1500:]); print(sh([exe, "-C", str(src), "build", "-c", config], env=env).stdout[-300:]); print([d.name for d in out.glob("batch*")]); print((out / ".ninja_log").read_text()[:1500])
        else: res.setdefault(k, []).append(s)
for k, v in res.items(): print(f"RES {project} {config} {k:32} median {statistics.median(v):6.2f} min {min(v):6.2f} {[round(x,2) for x in v]}")
