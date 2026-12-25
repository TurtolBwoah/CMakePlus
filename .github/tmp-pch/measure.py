"""Temporary: CMake+'s own code from the cache, before and after. measure.py <toolchain> name=exe ..."""
import os, shutil, subprocess, sys, time
tc, exes = sys.argv[1], dict(a.split("=") for a in sys.argv[2:])
S = r"D:\src"
shutil.copytree(".", S, ignore=shutil.ignore_patterns(".git", "bin-*", "build"))
open(S + r"\cmakeplus.toml", "a").write('\n[cache]\nbackend = "cmakeplus"\n')
def build(n, conf, store):
    env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc, CMAKEPLUS_CACHE_DIR=store, CMAKEPLUS_CACHE_VERIFY="0", CI="")
    shutil.rmtree(S + r"\out", ignore_errors=True)
    t = time.perf_counter()
    p = subprocess.run([os.path.abspath(exes[n]), "build", "-c", conf], cwd=S, env=env, capture_output=True, text=True, errors="replace")
    d = time.perf_counter() - t
    out = p.stdout + p.stderr
    if p.returncode: print(out[-4000:]); sys.exit(1)
    st = open(f"{S}\\out\\{conf}\\cache-status.txt", errors="replace").read().splitlines()
    miss = [l for l in st if l[:1] not in "HR"]
    return d, [l for l in out.splitlines() if l.startswith("cache:")], miss[:6]
for conf in ("debug", "release"):
    for n in exes:
        store = rf"D:\store-{n}-{conf}"
        print("RESULT", tc, conf, n, "cold", build(n, conf, store), "store MB", sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(store) for f in fs) >> 20, flush=True)
    for rep in range(3):
        for n in exes:
            print("RESULT", tc, conf, n, "from cache", build(n, conf, rf"D:\store-{n}-{conf}"), flush=True)
