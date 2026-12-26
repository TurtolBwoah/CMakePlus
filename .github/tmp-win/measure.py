# Temporary: full builds with project_pch on Windows.
import collections, os, re, shutil, subprocess, sys, time
name, tc, cfgs, work = sys.argv[1:5]
work = os.path.abspath(work); os.makedirs(work, exist_ok=True)
save = os.path.abspath("save"); os.makedirs(save, exist_ok=True)
REPS = int(os.environ.get("REPS", "1"))
exe, ninja = (os.path.abspath(os.path.join("bins", x + ".exe")) for x in ("cmakeplus", "ninja"))
def sh(cmd, cwd=None, ok=True, show=False, log=None):
    t = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, env=E, capture_output=True, text=True, encoding="utf-8", errors="replace")
    dt = time.perf_counter() - t
    if log: open(os.path.join(save, log), "w", encoding="utf-8").write(p.stdout + p.stderr)
    if (p.returncode and ok) or show: print("$", " ".join(cmd)[:300], "->", p.returncode, (p.stdout + p.stderr)[-4000:], flush=True)
    return dt, p
def vcenv():
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
    out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
    return dict(l.split("=",1) for l in out.splitlines() if "=" in l)
E = dict(os.environ)
E = {**vcenv(), "CMAKEPLUS_TOOLCHAIN": tc}
if tc == "cmakeplus-clang": sh([exe, "toolchain", "install"])
if tc == "msvc": cc = "cl"
elif tc == "clang-cl": cc = "C:/Program Files/LLVM/bin/clang-cl.exe"
else:
    d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang"); cc = os.path.join(d, os.listdir(d)[0], "bin", "clang-cl.exe").replace("\\", "/")
def kind(o):
    if o.endswith(".pch") or "/pch/" in o or "\\pch\\" in o: return "pch"
    return {".obj":"compile",".lib":"lib",".exe":"link",".pdb":"link",".dll":"link"}.get(os.path.splitext(o)[1], "other")
def summary(label, dt, path, top=0):
    r = {}
    for l in open(path, encoding="utf-8").read().splitlines():
        if l.startswith("#"): continue
        a, b, _, out, h = l.split("\t"); r.setdefault((int(a), int(b), h), out)
    rs = [(a, b, o) for (a, b, _), o in r.items()]; k = collections.defaultdict(lambda: [0, 0])
    for a, b, o in rs: k[kind(o)][0] += b - a; k[kind(o)][1] += 1
    print(f"RESULT {label}: wall {dt:.1f}s | " + " | ".join(f"{x} {v[0]/1000:.1f}s/{v[1]}" for x, v in sorted(k.items())), flush=True)
    for a, b, o in sorted(rs, key=lambda r: r[0]-r[1])[:top]: print(f"   top {(b-a)/1000:.1f}s at {a/1000:.1f} {o}")
    if top:
        for a, b, o in rs:
            if kind(o) == "pch": print(f"   pch {(b-a)/1000:.1f}s at {a/1000:.1f} {o}")
def symbols(root):  # {object: (symbols, code size)}
    objs = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, "obj")) for f in fs if f.endswith(".obj")]
    L = "C:/Program Files/LLVM/bin/"
    def one(o):
        n = subprocess.run([L + "llvm-nm", "--no-sort", "--format=just-symbols", o], capture_output=True, text=True, errors="replace").stdout
        z = subprocess.run([L + "llvm-size", "-A", o], capture_output=True, text=True, errors="replace").stdout
        return os.path.basename(o), (frozenset(n.split("\n")), sum(int(l.split()[1]) for l in z.splitlines() if l.startswith((".text", ".rdata", ".data", ".bss"))))
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(6) as ex: return dict(ex.map(one, objs))
def compare(a, b):
    ds = [k for k in a if k in b and a[k][0] != b[k][0]]; dz = [k for k in a if k in b and a[k][1] != b[k][1]]
    print(f"RESULT objects {len(a)}/{len(b)}: symbols differ in {len(ds)}, sizes in {len(dz)}")
    for k in ds[:6]: print("   ", k, "now only", sorted(a[k][0] - b[k][0])[:4], "before only", sorted(b[k][0] - a[k][0])[:4])
    for k in dz[:6]: print("   ", k, a[k][1], b[k][1])
POL = "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
url, tag, sub, opts = {
  "rocksdb": ("facebook/rocksdb", "v8.9.1", "", ["-DWITH_TESTS=OFF", "-DWITH_GFLAGS=OFF", "-DFAIL_ON_WARNINGS=OFF", "-DWITH_BENCHMARK_TOOLS=OFF", "-DPORTABLE=1"]),
  "protobuf": ("protocolbuffers/protobuf", "v21.12", "", ["-Dprotobuf_BUILD_TESTS=OFF"]),
  "flatbuffers": ("google/flatbuffers", "v2.0.8", "", []),
  "bullet": ("bulletphysics/bullet3", "3.25", "", ["-DBUILD_BULLET2_DEMOS=OFF","-DBUILD_CPU_DEMOS=OFF","-DBUILD_OPENGL3_DEMOS=OFF","-DBUILD_EXTRAS=OFF","-DBUILD_UNIT_TESTS=OFF"]),
}[name]
# Finds the compilers and saves that, for all variants.
w = os.path.join(work, "warm"); os.makedirs(w); open(os.path.join(w, "main.cpp"), "w").write("#include <vector>\nint main() {}\n")
open(os.path.join(w, "cmakeplus.toml"), "w").write('format = 1\n[project]\nname = "w"\n[target.w]\ntype = "executable"\nsources = ["main.cpp"]\n')
for c in ("cmakeplus.exe", "pr25.exe"):
    for g in cfgs.split(","): print("warm", sh([exe.replace("cmakeplus.exe", c), "build", "-c", g], cwd=w)[0])
r = os.path.join(work, name); subprocess.run(["git", "clone", "-q", "--depth", "1", "-b", tag, "https://github.com/" + url, r], check=True)
if name == "protobuf":  # CMake+ does not compile .rc files yet
    for f in ("protoc", "libprotobuf-lite", "libprotobuf", "libprotoc"):
        q = os.path.join(r, "cmake", f + ".cmake"); t = open(q).read(); open(q, "w").write(t.replace("${protobuf_version_rc_file}", ""))
for cfg in cfgs.split(","):
    b = os.path.join(r, "b-" + cfg)
    sh(["cmake", "-S", os.path.join(r, sub), "-B", b, "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}", "-DCMAKE_BUILD_TYPE=" + cfg.capitalize(), f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_CXX_COMPILER={cc}", POL, *opts], ok=True)
    man = os.path.join(r, "cmakeplus.toml")
    sh([exe, "import", "cmake", b, "--force", "-o", man], cwd=r, show=True)
    base = open(man, encoding="utf-8").read(); shutil.copy(man, os.path.join(save, f"{cfg}.toml"))
    if os.environ.get("PLAN_ONLY"):
        for i in range(3):
            for d in ("out", ".cmakeplus"): shutil.rmtree(os.path.join(r, d, cfg), ignore_errors=True)
            dt, p = sh([exe, "--log=debug", "graph", "-c", cfg], cwd=r, ok=False, log=f"{cfg}-plan{i}.log"); ls = (p.stdout + p.stderr).splitlines()
            print(f"RESULT {name} {tc} {cfg} plan {dt:.2f}s", [l for l in ls if "PCHs:" in l or "planned" in l])
            print("\n".join("RESULT " + l for l in ls if "PHASE" in l))
        if name == "flatbuffers" and tc == "msvc":
            w = [l.rstrip() for l in open("C:/Program Files (x86)/Windows Kits/10/include/10.0.26100.0/um/winnt.h", encoding="utf-8", errors="replace")]
            for i, l in enumerate(w):
                if re.match(r"\s*#\s*define\s+memcpy\b", l): print("\n".join("RESULT W " + str(k) + " " + w[k][:110] for k in range(max(0, i - 400), i + 3) if w[k].lstrip().startswith("#")))
        print("\n".join(l[:200] for l in ls if re.search(r"project PCH \w+: ", l)))
        c = collections.Counter(re.sub(r".*sees another", "sees another", l.split(": ", 3)[-1])[:220] for l in ls if "not for" in l)
        for k, v in c.most_common(25): print("   why", v, k)
        continue
    syms = {}
    for rep in range(REPS):
        if os.environ.get("CMAKE_TOO", "0") == "1" and rep == 0:
            sh([ninja, "-C", b, "-t", "clean"]); lg = os.path.join(b, ".ninja_log")
            if os.path.exists(lg): os.remove(lg)
            t, p = sh([ninja, "-C", b, "-k", "0"], log=f"{cfg}-cmake.log"); summary(f"{name} {tc} {cfg} cmake rc {p.returncode}", t, lg, 6 if rep == 0 else 0)
        for vn, on in (("now", True), ("pr25", True), ("before", False)) [::1 if rep % 2 == 0 else -1] if os.environ.get("BEFORE", "1") == "1" else (("now", True),):
            t = base if on else re.sub(r"(?m)^project_pch = true", "project_pch = false", base)
            open(man, "w", encoding="utf-8", newline="\n").write(t)
            for d in ("out", ".cmakeplus"): shutil.rmtree(os.path.join(r, d, cfg), ignore_errors=True)
            dt, p = sh([exe.replace("cmakeplus.exe", "pr25.exe") if vn == "pr25" else exe, "--log=debug", "build", "-c", cfg, "--keep-going"] if on else [exe, "build", "-c", cfg, "--keep-going"], cwd=r, ok=False, log=f"{cfg}-{vn}.log")
            if os.environ.get("SYMBOLS") and rep == 0:
                syms[vn] = symbols(os.path.join(r, "out", cfg))
                if vn == "before": compare(syms["now"], syms["before"]); compare(syms["pr25"], syms["before"])
            if p.returncode: print((p.stdout+p.stderr)[-3000:])
            try: summary(f"{name} {tc} {cfg} {vn} rc {p.returncode}", dt, os.path.join(r, "out", cfg, ".ninja_log"), 10 if rep == 0 else 0)
            except Exception as x: print("RESULT", vn, dt, p.returncode, x)
            print("\n".join(l[:300] for l in (p.stdout + p.stderr).splitlines() if "may read" in l and " 0 files" not in l or "project PCHs:" in l or "planned" in l or re.search(r"project PCH \w+: ", l) or "without it" in l or "failed with a project" in l))
            shutil.copy(os.path.join(r, "out", cfg, ".ninja_log"), os.path.join(save, f"{cfg}-{vn}.ninja_log"))
            if on:
                for f in ("project-pch.txt", "pch-unsafe.txt", "build.ninja"):
                    q = os.path.join(r, "out", cfg, f)
                    if os.path.exists(q): shutil.copy(q, os.path.join(save, f"{cfg}-{f}"))
    if tc != "msvc" and cfg == "debug" and os.environ.get("TRACE"):
        sh([exe, "build", "-c", cfg, "--time-trace", "--keep-going"], cwd=r, ok=False)
        sh([exe, "report", "-c", cfg], cwd=r, ok=False, show=True)
