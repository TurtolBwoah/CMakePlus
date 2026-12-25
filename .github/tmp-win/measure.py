import collections, os, re, shutil, subprocess, sys, time, tempfile
exe, tc, src, work = sys.argv[1:5]
exe, src, work = map(os.path.abspath, (exe, src, work))
COPY = ["cmakeplus.toml","src","tests/unit","tests/manifest","third_party/blake3","third_party/catch2","third_party/flamegrapher","third_party/tomlplusplus","third_party/zstd"]
def sh(cmd, cwd=None, env=None, ok=True, show=False):
    t = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", shell=isinstance(cmd, str))
    dt = time.perf_counter() - t
    if (p.returncode and ok) or show: print("$", cmd if isinstance(cmd, str) else " ".join(cmd)[:300], "->", p.returncode, (p.stdout + p.stderr)[-3000:], flush=True)
    return dt, p
def vcenv():
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
    out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
    return dict(l.split("=",1) for l in out.splitlines() if "=" in l)
def log(path):
    rows = {}
    for l in open(path, encoding="utf-8"):
        if l.startswith("#"): continue
        a, b, _, out, h = l.rstrip("\n").split("\t"); rows[(a, b, h)] = out if (a,b,h) not in rows else rows[(a,b,h)]
    return [(int(a), int(b), o) for (a, b, _), o in rows.items()]
def kind(o):
    if o.endswith(".pch") or "/pch/" in o: return "pch"
    return {".obj":"compile",".lib":"lib",".exe":"link",".pdb":"link",".dll":"link"}.get(os.path.splitext(o)[1], "other")
def summary(name, dt, path):
    rows = log(path); k = collections.defaultdict(lambda: [0, 0])
    for a, b, o in rows: k[kind(o)][0] += b - a; k[kind(o)][1] += 1
    span = max(b for _, b, _ in rows) - min(a for a, _, _ in rows)
    print(f"RESULT {name}: wall {dt:.2f}s ninja {span/1000:.2f}s | " + " | ".join(f"{x} {v[0]/1000:.1f}s/{v[1]}" for x, v in sorted(k.items())), flush=True)
    return rows
def main():
    env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc)
    if tc == "cmakeplus-clang": sh([exe, "toolchain", "install"], cwd=src, env=env, show=True)
    root = os.path.join(work, "self")
    for r in COPY:
        s, d = os.path.join(src, r), os.path.join(root, r)
        shutil.copytree(s, d) if os.path.isdir(s) else (os.makedirs(os.path.dirname(d), exist_ok=True), shutil.copy2(s, d))
    sh([exe, "doctor"], cwd=root, env=env, show=True)
    for cfg in ("debug", "release", "debug", "release"):
        shutil.rmtree(os.path.join(root, "out", cfg), ignore_errors=True); shutil.rmtree(os.path.join(root, ".cmakeplus", cfg), ignore_errors=True)
        dt, p = sh([exe, "build", "-c", cfg, "--log=debug"], cwd=root, env=env)
        rows = summary(f"self {cfg}", dt, os.path.join(root, "out", cfg, ".ninja_log"))
        print("\n".join(l for l in (p.stdout + p.stderr).splitlines() if "ms" in l or "warning" in l)[:1500])
    for a, b, o in sorted(rows, key=lambda r: r[0]-r[1])[:12]: print("   top", (b-a)/1000, a/1000, o)
    for size, extra in (("10,20,10", []), ("20,50,10", ["--empty"])):
        e = {**vcenv(), "CMAKEPLUS_TOOLCHAIN": tc}
        if tc != "msvc":
            d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang") if tc == "cmakeplus-clang" else r"C:\Program Files\LLVM\bin"
            if tc == "cmakeplus-clang": d = os.path.join(d, os.listdir(d)[0], "bin")
            e["CC"] = e["CXX"] = os.path.join(d, "clang-cl.exe").replace("\\", "/")
        dt, p = sh([sys.executable, os.path.join(src, "bench/harness/bench.py"), "--cmakeplus", exe, "--work", os.path.join(work, "bench"), "--only", "1", "--reps", "3", "--size", size, *extra], env=e, show=True)
        summary("synthetic " + size, 0, os.path.join(work, "bench", "F-N", "out", "debug", ".ninja_log"))
        summary("synthetic cmake " + size, 0, os.path.join(work, "bench", "B-CN", "build-cmake", ".ninja_log"))
main()
import runpy
x = os.path.join(os.path.dirname(os.path.abspath(__file__)), "exp.py")
if os.path.exists(x): runpy.run_path(x, init_globals=dict(globals()), run_name="exp")
