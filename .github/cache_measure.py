"""Temporary: clean builds from the cache, main against this branch."""
import os, shutil, statistics, subprocess, sys, time
sys.path.insert(0, "bench/harness")
import gen_synthetic
W = os.path.abspath(os.environ.get("RUNNER_TEMP", ".") + "/cm")
exes = {n: os.path.abspath(p) for n, p in (a.split("=") for a in sys.argv[1:])}
for tc in ("msvc", "clang-cl"):
    for libs, tus, empty in ((10, 20, False), (10, 60, True)):
        rows = {n: [] for n in exes}
        cold = {}
        for rep in range(4):
            for n, exe in exes.items():
                r = f"{W}/{tc}-{tus}-{n}"
                if rep == 0:
                    gen_synthetic.generate(r, libs, tus, 10, 3, empty)
                    with open(r + "/cmakeplus.toml", "a") as f:
                        f.write('\n[cache]\nbackend = "cmakeplus"\n')
                shutil.rmtree(r + "/out", ignore_errors=True)
                env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc, CMAKEPLUS_CACHE_DIR=r + "/cc", CMAKEPLUS_CACHE_VERIFY="0")
                t = time.perf_counter()
                p = subprocess.run([exe, "--log=debug", "build", "-c", "debug"], cwd=r, env=env, capture_output=True, text=True, errors="replace")
                d = time.perf_counter() - t
                out = p.stdout + p.stderr
                if p.returncode:
                    print(out[-3000:])
                    sys.exit(1)
                last = [l for l in out.splitlines() if l.startswith("cache:") or "time:" in l]
                if rep == 0:
                    cold[n] = d
                else:
                    rows[n].append(d)
                if rep in (0, 3):
                    print(tc, libs * tus, n, rep, f"{d:.2f}", " | ".join(last), flush=True)
        for n in exes:
            print(f"RESULT {tc} {libs * tus} files {n}: cold {cold[n]:.2f} all-hit {statistics.median(rows[n]):.3f}", flush=True)
