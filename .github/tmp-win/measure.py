import collections, os, re, shutil, subprocess, sys, time, tempfile
part, tc, src, work = sys.argv[1:5]
src, work = map(os.path.abspath, (src, work))
BASE, NEW = (os.path.join(src, d, "cmakeplus.exe") for d in ("bin-base", "bin-new"))
ALT = os.path.join(src, "bin-alt", "cmakeplus.exe")
exe = NEW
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
def install(env):
    if tc == "cmakeplus-clang": sh([exe, "toolchain", "install"], cwd=src, env=env)
def copy():
    root = os.path.join(work, "self")
    for r in COPY:
        s, d = os.path.join(src, r), os.path.join(root, r)
        shutil.copytree(s, d) if os.path.isdir(s) else (os.makedirs(os.path.dirname(d), exist_ok=True), shutil.copy2(s, d))
    return root
def clean(root, cfg):
    for d in ("out", ".cmakeplus"): shutil.rmtree(os.path.join(root, d, cfg), ignore_errors=True)
def selfbuild(names, reps, cfgs=("debug", "release")):
    env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc); install(env); root = copy()
    sh([exe, "doctor"], cwd=root, env=env, show=True)
    for cfg in cfgs:
        for rep in range(reps):
            for name, x in names:
                clean(root, cfg)
                dt, p = sh([x, "--log=debug", "build", "-c", cfg], cwd=root, env=env)
                rows = summary(f"self {cfg} {name}", dt, os.path.join(root, "out", cfg, ".ninja_log"))
                txt = [l for l in (p.stdout + p.stderr).splitlines() if "warning" in l or " ms" in l or " us" in l]
                if rep == 0: print("\n".join(txt)[:1500])
        for a, b, o in sorted(rows, key=lambda r: r[0]-r[1])[:14]: print("   top", (b-a)/1000, a/1000, o)
        for a, b, o in sorted(rows, key=lambda r: -r[1])[:8]: print("   last", (b-a)/1000, b/1000, o)
def synthetic(names):
    e = {**vcenv(), "CMAKEPLUS_TOOLCHAIN": tc}; install(e)
    if tc != "msvc":
        d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang") if tc == "cmakeplus-clang" else r"C:\Program Files\LLVM\bin"
        if tc == "cmakeplus-clang": d = os.path.join(d, os.listdir(d)[0], "bin")
        e["CC"] = e["CXX"] = os.path.join(d, "clang-cl.exe").replace("\\", "/")
    for size, extra in (("10,20,10", []), ("10,50,10", ["--empty"])):
        for name, x in names:
            w = os.path.join(work, "bench")
            dt, p = sh([sys.executable, os.path.join(src, "bench/harness/bench.py"), "--cmakeplus", x, "--work", w, "--only", "1", "--reps", "3", "--size", size, *extra], env=e)
            print("RESULT synthetic", size, name, p.stdout.strip().splitlines()[0], flush=True)
            summary(f"synthetic {size} {name}", 0, os.path.join(w, "F-N", "out", "debug", ".ninja_log"))
            summary(f"synthetic cmake {size}", 0, os.path.join(w, "B-CN", "build-cmake", ".ninja_log"))
both = (("base", BASE), ("new", NEW))
if part == "self": selfbuild((("alt", ALT), ("new", NEW)), 3)
elif part == "synthetic": synthetic(both)
elif part == "syn-new": synthetic(both[1:])
elif part == "import":
    e = {**vcenv(), "CMAKEPLUS_TOOLCHAIN": tc}; install(e)
    if tc == "msvc": cc = "cl"
    elif tc == "clang-cl": cc = r"C:/Program Files/LLVM/bin/clang-cl.exe"
    else:
        d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang"); cc = os.path.join(d, os.listdir(d)[0], "bin", "clang-cl.exe").replace("\\", "/")
    for name, url, tag, opts in (("abseil", "abseil/abseil-cpp", "20250127.1", ["-DABSL_PROPAGATE_CXX_STD=ON", "-DCMAKE_CXX_STANDARD=17", "-DBUILD_TESTING=OFF"]), ("yaml-cpp", "jbeder/yaml-cpp", "0.8.0", ["-DYAML_CPP_BUILD_TESTS=OFF", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"]), ("fmt", "fmtlib/fmt", "11.2.0", [])):
        r = os.path.join(work, name); sh(["git", "clone", "-q", "--depth", "1", "-b", tag, "https://github.com/" + url, r])
        for cfg, ct in (("debug", "Debug"), ("release", "Release")):
            b = os.path.join(r, "b-" + cfg); ninja = os.path.join(os.path.dirname(exe), "ninja.exe")
            t1, _ = sh(["cmake", "-S", r, "-B", b, "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DCMAKE_BUILD_TYPE={ct}", f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_CXX_COMPILER={cc}", "-DCMAKE_POLICY_DEFAULT_CMP0141=NEW", "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=" + ("Embedded" if cfg == "debug" else ""), *opts], env=e)
            t2 = 0; b == b and cfg == "debug" and sh([ninja, "-C", b, "-t", "clean"], env=e)
            if cfg == "debug": sh([exe, "import", "cmake", b, "--force", "-o", os.path.join(r, "cmakeplus.toml")], cwd=r, env=e, show=True)
            for rep in range(5):
                for vn, vx in (("new", NEW), ("alt", ALT)):
                    clean(r, cfg); t3, p = sh([vx, "build", "-c", cfg], cwd=r, env=e)
                    print(f"RESULT import {name} {cfg} {vn}: {t3:.2f} rc {p.returncode}", flush=True)
            try: summary(f"{name} {cfg}", t3, os.path.join(r, "out", cfg, ".ninja_log"))
            except Exception as x: print(x)
            w = [l for l in (p.stdout + p.stderr).splitlines() if "warning" in l]; print(len(w), "warnings"); print("\n".join(w[:6]))
else:
    CFG = part.split('-')[1]; selfbuild(both[1:], 1, (CFG,))
    import runpy
    runpy.run_path(os.path.join(os.path.dirname(os.path.abspath(__file__)), "exp.py"), init_globals=dict(globals()), run_name="exp")
