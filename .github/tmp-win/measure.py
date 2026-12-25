import collections, os, re, shutil, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
part, tc, src, work = sys.argv[1:5]
src, work = map(os.path.abspath, (src, work))
os.makedirs(work, exist_ok=True)
BIN = os.path.join(src, "bins", "bin-new") if os.path.isdir(os.path.join(src, "bins", "bin-new")) else os.path.join(src, "bins")
exe, ninja = (os.path.join(BIN, x + ".exe") for x in ("cmakeplus", "ninja"))
msvc = tc == "msvc"
MAIN = os.path.join(src, "bins", "bin-main", "cmakeplus.exe")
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
E = {**vcenv(), "CMAKEPLUS_TOOLCHAIN": tc}
if tc == "cmakeplus-clang": sh([exe, "toolchain", "install"], cwd=src, env=E)
def kind(o):
    if o.endswith(".pch") or "/pch/" in o: return "pch"
    return {".obj":"compile",".lib":"lib",".exe":"link",".pdb":"link",".dll":"link"}.get(os.path.splitext(o)[1], "other")
def rows(path, skip=0):
    r = {}
    for l in open(path, encoding="utf-8").read().splitlines()[skip:]:
        if l.startswith("#"): continue
        a, b, _, out, h = l.split("\t"); r.setdefault((int(a), int(b), h), out)
    return [(a, b, o) for (a, b, _), o in r.items()]
def summary(name, dt, path, top=0, skip=0):
    rs = rows(path, skip); k = collections.defaultdict(lambda: [0, 0])
    for a, b, o in rs: k[kind(o)][0] += b - a; k[kind(o)][1] += 1
    links = [(a, b) for a, b, o in rs if kind(o) == "link"]
    tail = f" | first link at {min(a for a, _ in links)/1000:.1f} last end {max(b for _, b in links)/1000:.1f}" if links else ""
    print(f"RESULT {name}: wall {dt:.2f}s | " + " | ".join(f"{x} {v[0]/1000:.1f}s/{v[1]}" for x, v in sorted(k.items())) + tail, flush=True)
    for a, b, o in sorted(rs, key=lambda r: r[0]-r[1])[:top]: print("   top", (b-a)/1000, "at", a/1000, o)
def copy(name="self"):
    root = os.path.join(work, name)
    for r in COPY:
        s, d = os.path.join(src, r), os.path.join(root, r)
        shutil.copytree(s, d) if os.path.isdir(s) else (os.makedirs(os.path.dirname(d), exist_ok=True), shutil.copy2(s, d))
    return root
def clean(root, cfg="release"):
    for d in ("out", ".cmakeplus"): shutil.rmtree(os.path.join(root, d, cfg), ignore_errors=True)
def manifest(root, extra): 
    p = os.path.join(root, "cmakeplus.toml"); o = p + ".orig"
    if not os.path.exists(o): shutil.copy2(p, o)
    t = open(o, encoding="utf-8").read()
    if extra:
        if "[configs.release]" in t: t = t.replace("[configs.release]\n", "[configs.release]\n" + extra + "\n")
        else: t += "\n[configs.debug]\n[configs.release]\n" + extra + "\n"
    open(p, "w", encoding="utf-8", newline="\n").write(t)
def build(root, name, top=0, quiet=False, cfg="release", x=None):
    dt, p = sh([x or exe, "build", "-c", cfg], cwd=root, env=E)
    txt = [l for l in (p.stdout + p.stderr).splitlines() if "unity" in l or "warning" in l]
    if txt and not quiet: print("\n".join(txt)[:1200])
    try: summary(f"{name} rc {p.returncode}", dt, os.path.join(root, "out", cfg, ".ninja_log"), top)
    except Exception as x: print("RESULT", name, dt, p.returncode, x)
    return p
if part == "self":
    root = copy(); sh([exe, "doctor"], cwd=root, env=E, show=True)
    V = [("main", "", MAIN), ("new", "", exe), ("new embedded", 'debug_info = "embedded"', exe), ("new unity", "unity = { enabled = true }", exe)]
    for rep in range(3):
        for n, x, b in V: manifest(root, x); clean(root); build(root, f"self {tc} {n}", 3 if rep == 0 else 0, rep > 0, x=b)
elif part == "lto":
    root = copy()
    for k in ("thin",) if msvc else ("thin", "full"):
        for rep in range(2):
            for n, b in (("main", MAIN), ("new", exe)): manifest(root, f'lto = "{k}"'); clean(root); build(root, f"self {tc} lto {k} {n}", 0, True, x=b)
elif part == "import":
    if msvc: cc = "cl"
    elif tc == "clang-cl": cc = r"C:/Program Files/LLVM/bin/clang-cl.exe"
    else:
        d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang"); cc = os.path.join(d, os.listdir(d)[0], "bin", "clang-cl.exe").replace("\\", "/")
    P = (("fmt", "fmtlib/fmt", "11.2.0", []), ("yaml-cpp", "jbeder/yaml-cpp", "0.8.0", ["-DYAML_CPP_BUILD_TESTS=OFF", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"]),
         ("leveldb", "google/leveldb", "1.23", ["-DLEVELDB_BUILD_TESTS=OFF", "-DLEVELDB_BUILD_BENCHMARKS=OFF", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"]),
         ("abseil", "abseil/abseil-cpp", "20250127.1", ["-DABSL_PROPAGATE_CXX_STD=ON", "-DCMAKE_CXX_STANDARD=17", "-DBUILD_TESTING=OFF"]))
    for name, url, tag, opts in P:
        r = os.path.join(work, name); sh(["git", "clone", "-q", "--depth", "1", "-b", tag, "https://github.com/" + url, r])
        b = os.path.join(r, "b-release")
        sh(["cmake", "-S", r, "-B", b, "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}", "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_CXX_COMPILER={cc}", *opts], env=E)
        for bn, f in ((MAIN, "main.toml"), (exe, "new.toml")): sh([bn, "import", "cmake", b, "--force", "-o", os.path.join(r, f)], cwd=r, env=E, show=True)
        shutil.copy2(os.path.join(r, "new.toml"), os.path.join(r, "cmakeplus.toml"))
        print(re.findall(r"\[configs.*?(?=\n\[target)", open(os.path.join(r, "cmakeplus.toml"), encoding="utf-8").read(), re.S)[:1])
        for rep in range(3):
            sh([ninja, "-C", b, "-t", "clean"], env=E); lg = os.path.join(b, ".ninja_log")
            if os.path.exists(lg): os.remove(lg)
            t, p = sh([ninja, "-C", b], env=E); summary(f"import {name} cmake", t, lg)
            for vn, x, bn in (("main", "", MAIN), ("new", "", exe), ("new unity", "unity = { enabled = true }", exe)):
                shutil.copy2(os.path.join(r, "main.toml" if bn == MAIN else "new.toml"), os.path.join(r, "cmakeplus.toml.orig"))
                manifest(r, x); clean(r); build(r, f"import {name} {vn}", 3 if rep == 0 else 0, rep > 0, x=bn)
