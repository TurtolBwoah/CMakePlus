# Temporary: main against the branch with every speedup, on real projects.
# measure.py <project> <toolchain> <config> <work>; tools in $BINS/old and $BINS/new.
import collections, hashlib, json, os, re, shutil, statistics as st, subprocess, sys, time
name, tc, cfg, work = sys.argv[1:5]
WIN = os.name == "nt"; X = ".exe" if WIN else ""
work = os.path.abspath(work); os.makedirs(work, exist_ok=True)
BINS = os.path.abspath(os.environ.get("BINS", "bins")); REPS = int(os.environ.get("REPS", "3")); PARTS = os.environ.get("PARTS", "first,full,noop,edit,cache,test,check").split(",")
tool = {v: os.path.join(BINS, v, "cmakeplus" + X) for v in ("old", "new")}; ninja = os.path.join(BINS, "new", "ninja" + X)
E = {}
def log(*a): print(*a, flush=True)
def sh(cmd, cwd=None, ok=True, **env):
    t = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, env={**E, **env}, capture_output=True, text=True, encoding="utf-8", errors="replace")
    dt = time.perf_counter() - t
    if p.returncode and ok: log("FAILED", " ".join(cmd)[:300], "->", p.returncode, (p.stdout + p.stderr)[-3000:])
    return dt, p
def rm(p):
    for i in range(20):
        shutil.rmtree(p, ignore_errors=True)
        if not os.path.exists(p): return
        time.sleep(.2)
    raise SystemExit("cannot remove " + p)
E = dict(os.environ)
if WIN:
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe", "-latest", "-property", "installationPath"], capture_output=True, text=True).stdout.strip()
    out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
    E = dict(l.split("=", 1) for l in out.splitlines() if "=" in l)
E["CMAKEPLUS_TOOLCHAIN"] = tc
if tc == "cmakeplus-clang": sh([tool["new"], "toolchain", "install"])
def clangdir():
    d = os.path.join(E["LOCALAPPDATA"], "cmakeplus", "clang") if WIN else os.path.expanduser("~/.local/share/cmakeplus/clang")
    if not os.path.isdir(d): d = os.path.expanduser("~/.cache/cmakeplus/clang")
    return os.path.join(d, sorted(os.listdir(d))[-1])
if tc == "cmakeplus-clang":
    d = clangdir(); E["CMAKEPLUS_CLANG_DIR"] = d
    cc = [os.path.join(d, "bin", c + X).replace("\\", "/") for c in (("clang-cl", "clang-cl") if WIN else ("clang", "clang++"))]
else: cc = {"msvc": ["cl"] * 2, "clang-cl": ["C:/Program Files/LLVM/bin/clang-cl.exe"] * 2, "gcc": ["gcc", "g++"]}[tc]

url, tag, opts = {
  "abseil": ("abseil/abseil-cpp", "20240722.0", ["-DABSL_PROPAGATE_CXX_STD=ON", "-DCMAKE_CXX_STANDARD=17"]),
  "re2": ("google/re2", "2022-12-01", ["-DRE2_BUILD_TESTING=ON"]),
  "protobuf": ("protocolbuffers/protobuf", "v21.12", ["-Dprotobuf_BUILD_TESTS=OFF"]),
  "flatbuffers": ("google/flatbuffers", "v2.0.8", ["-DCMAKE_CXX_FLAGS=" + ("/EHsc" if WIN else "-Wno-error")]),
  "googletest": ("google/googletest", "v1.14.0", ["-Dgtest_build_tests=ON", "-Dgmock_build_tests=ON"]),
  "rocksdb": ("facebook/rocksdb", "v8.9.1", ["-DWITH_TESTS=OFF", "-DWITH_GFLAGS=OFF", "-DFAIL_ON_WARNINGS=OFF", "-DWITH_BENCHMARK_TOOLS=OFF", "-DWITH_TOOLS=OFF", "-DWITH_CORE_TOOLS=OFF", "-DPORTABLE=1"]),
}[name]
src = os.environ.get("SRC")
base = os.path.join(work, "src")
if src: shutil.copytree(src, base, dirs_exist_ok=True)
elif not os.path.isdir(base): subprocess.run(["git", "clone", "-q", "-c", "core.autocrlf=false", "--depth", "1", "-b", tag, "https://github.com/" + url, base], check=True)
if name == "protobuf" and WIN:  # CMake+ does not compile .rc files yet
    for f in ("protoc", "libprotobuf-lite", "libprotobuf", "libprotoc"):
        q = os.path.join(base, "cmake", f + ".cmake"); t = open(q).read(); open(q, "w").write(t.replace("${protobuf_version_rc_file}", ""))
if name == "rocksdb":  # the import leaves out the file that CMake generates
    q = os.path.join(base, "util", "build_version.cc"); t = open(q + ".in").read() if os.path.exists(q + ".in") else ""
    if t: open(q, "w").write(re.sub(r"@\w+@", "0", t))

def err(p): return "\n".join([l[:300] for l in (p.stdout + p.stderr).splitlines() if re.search("error|FAILED|warning: |cannot", l)][:12])
R = {}; V = ("old", "new")
def rec(what, v, dt): R.setdefault(what, {}).setdefault(v, []).append(round(dt, 4))
def show(what):
    r = R[what]; o, n = (st.median(r[v]) if r.get(v) else float("nan") for v in V)
    log(f"RESULT {name} {tc} {cfg} | {what} | old {o:.3f} new {n:.3f} | x{n / o:.2f} | {r if len(r["new"]) < 6 else ""}")
W = {v: os.path.join(work, v, name) for v in V}
cd = {v: os.path.join(work, "ucache-" + v) for v in V}
UC = "LOCALAPPDATA" if WIN else "XDG_CACHE_HOME"
def env(v, **k): return {UC: cd[v], **k}
def build(v, *a, ok=True, c=None, **k): return sh([tool[v], "build", "-c", c or cfg, "--keep-going", *a], W[v], ok, **env(v, **k))
def order(i): return V if i % 2 == 0 else V[::-1]
def wipe(v):
    for d in ("out", ".cmakeplus"): rm(os.path.join(W[v], d, cfg))
def steps(p): return sum(1 for l in p.stdout.splitlines() if re.match(r"\[\d+/\d+\]", l))

for v in V:
    rm(W[v]); shutil.copytree(base, W[v]); b = os.path.join(W[v], "cb")
    dt, p = sh(["cmake", "-S", W[v], "-B", b, "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}", "-DCMAKE_BUILD_TYPE=" + cfg.capitalize(), f"-DCMAKE_C_COMPILER={cc[0]}", f"-DCMAKE_CXX_COMPILER={cc[1]}", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", *opts])
    log("cmake configure", round(dt, 2))
    sh([tool["new"], "import", "cmake", b, "--force"], W[v], **env(v))  # writes the File API reply
    os.remove(os.path.join(W[v], "cmakeplus.toml")); rm(cd[v]); shutil.rmtree(os.path.join(W[v], ".cmakeplus"), ignore_errors=True)
failed = {}
for i in range(2):  # from a configured CMake build folder to a finished build, nothing known yet
    for v in order(i):
        rm(cd[v]); wipe(v); rm(os.path.join(W[v], ".cmakeplus"))
        t, p = sh([tool[v], "import", "cmake", "cb", "--force"], W[v], **env(v)); rec("import", v, t)
        t2, p = sh([tool[v], "graph", "-c", cfg], W[v], **env(v)); rec("detect+plan", v, t2)
        wipe(v)
        t3, p = build(v, ok=False); failed[v] = p.returncode
        rec("first build after detection", v, t3); rec("import to first build", v, t + t2 + t3)
        if i == 0:
            log(v, "rc", p.returncode, "steps", steps(p)); log("\n".join((p.stdout + p.stderr).splitlines()[-4:])[-900:])
            shutil.copy(os.path.join(W[v], "cmakeplus.toml"), os.path.join(work, v + ".toml"))
            if p.returncode: log("\n".join(l for l in (p.stdout + p.stderr).splitlines() if "error" in l or "FAILED" in l)[:2500])
    if name == "rocksdb" and i == 0 and WIN: break
for w in ("import", "detect+plan", "first build after detection", "import to first build"): show(w)

# Which project headers do the sources read? From main's dependency log, which lists all of them.
def deps(v):
    p = sh([os.path.join(BINS, v, "ninja" + X), "-f", f"out/{cfg}/build.ninja", "-t", "deps"], W[v], False)[1].stdout
    r = {}; cur = None
    for l in p.splitlines():
        if l.startswith("    "):
            f = os.path.normpath(os.path.join(W[v], l.strip()))
            if os.path.normcase(f).startswith(os.path.normcase(W[v]) + os.sep): r[cur].add(os.path.relpath(f, W[v]).replace("\\", "/"))
        elif ": #deps" in l: cur = l.split(": #deps")[0]; r[cur] = set()
    return r
D = deps("old"); use = collections.Counter(h for o, fs in D.items() for h in fs if re.search(r"\.(h|hpp|hh|inc)$", h) and not h.startswith(("out/", ".cmakeplus/", "cb/")))
rank = [h for h, _ in sorted(use.items(), key=lambda x: (-x[1], x[0]))]
heads = [rank[int(len(rank) * f)] for f in (0, .05, .15, .3, .6)] if rank else []
srcs = sorted({f for fs in D.values() for f in fs if re.search(r"\.(cc|cpp|cxx|c)$", f) and not f.startswith("out/")})
if not srcs:  # MSVC's lists leave out the source itself
    srcs = sorted({os.path.relpath(e["file"] if os.path.isabs(e["file"]) else os.path.join(e["directory"], e["file"]), W["old"]).replace("\\", "/") for e in json.load(open(os.path.join(W["old"], "out", cfg, "compile_commands.json"), encoding="utf-8"))})
    srcs = [s for s in srcs if not s.startswith(("out/", "..", "cb/")) and s.endswith((".cc", ".cpp"))]
log("objects", len(D), "headers", len(rank), "picked", [(h, use[h]) for h in heads])
saved = {v: {} for v in V}
def edit(v, rel, f):
    p = os.path.join(W[v], rel); saved[v].setdefault(rel, open(p, "rb").read()); t = open(p, encoding="utf-8", errors="surrogateescape", newline="").read(); time.sleep(.03)
    open(p, "w", encoding="utf-8", errors="surrogateescape", newline="").write(f(t))
def timed(what, rel, fs, reps):
    n = {}
    for i in range(reps):
        for v in order(i):
            edit(v, rel, fs(i)); time.sleep(1.1 if tc == "msvc" else .1)
            t, p = build(v, ok=False); rec(what, v, t); n[v] = steps(p)
            if p.returncode != failed[v]: log("UNEXPECTED rc", what, v, p.returncode, err(p))
    show(what); log("   steps", n)
if "full" in PARTS:
    for i in range(REPS):
        for v in order(i): wipe(v); rec("full build", v, build(v, ok=False)[0])
    show("full build")
if "noop" in PARTS:
    for v in V: build(v, ok=False)
    if not failed["old"] and not failed["new"]:
        for i in range(15):
            for v in order(i): rec("nothing changed", v, build(v)[0])
        show("nothing changed")
if "edit" in PARTS and srcs:
    big = rank[0]; mid = rank[int(len(rank) * .3)]; s = srcs[len(srcs) // 2]
    cm = "\n/* note %d */\n"; fn = "int zz_decl_%d(void);\n"
    heavy = name in ("rocksdb", "googletest", "protobuf")
    timed(f"code edit in source {s}", s, lambda i: lambda t: t + f"\nint zz_edit_{i}(void);\nint zz_edit_{i}(void) {{ return {i}; }}\n", 7)
    timed(f"comment edit in source", s, lambda i: lambda t: t + cm % i, 5)
    timed(f"comment edit in most used header {big} ({use[big]})", big, lambda i: lambda t: t + cm % i, 3)
    timed(f"code edit in source after that header's comment", s, lambda i: lambda t: t + f"\nint zz_again_{i}(void);\nint zz_again_{i}(void) {{ return {i}; }}\n", 1)
    timed(f"code edit in source, next", s, lambda i: lambda t: t + f"\nint zz_next_{i}(void);\nint zz_next_{i}(void) {{ return {i}; }}\n", 3)
    timed(f"code edit in header {mid} ({use[mid]})", mid, lambda i: lambda t: fn % i + t, 3)
    timed(f"code edit in most used header", big, lambda i: lambda t: fn % (100 + i) + t, 1 if heavy else 2)
    for v in V:
        for h, t in saved[v].items(): open(os.path.join(W[v], h), "wb").write(t)
def outputs(v):
    r = {}; b = os.path.join(W[v], "out", cfg)
    for d in ("bin", "lib", "obj"):
        for q, ds, fs in os.walk(os.path.join(b, d)):
            for f in fs:
                if re.search(r"\.(d|rsp|ilk|exp|key|pdb|gch|pch|tmp)$", f) or "pch" in os.path.relpath(q, b) or "pch" in f.lower(): continue
                p = os.path.join(q, f)
                if f.endswith(".a"): r[os.path.relpath(p, b)] = "thin"; continue
                r[os.path.relpath(p, b)] = hashlib.sha256(open(p, "rb").read()).hexdigest()
    return r
def compare(a, b, what):
    d = sorted(k for k in a.keys() & b.keys() if a[k] != b[k]); m = sorted(a.keys() ^ b.keys())
    log(f"CHECK {name} {tc} {cfg} | {what} | {len(b)} files | {'SAME' if not d and not m else 'DIFFERENT'} {len(d)} {d[:6]} {m[:6]}"); return not d and not m
def clean_same(v, what, **k):  # incremental result against a clean build with the same choice of headers
    a = outputs(v); o = os.path.join(W[v], "out", cfg); s = os.path.join(o, "project-pch.txt"); keep = open(s, "rb").read() if os.path.exists(s) else None
    wipe(v)
    if keep is not None: os.makedirs(o); open(s, "wb").write(keep)
    _, p = build(v, ok=False, **k)
    if p.returncode != failed[v]: log("UNEXPECTED rc of clean build", what, p.returncode, err(p))
    return compare(a, outputs(v), what)
man = os.path.join(W["new"], "cmakeplus.toml"); plain = {v: open(os.path.join(W[v], "cmakeplus.toml"), encoding="utf-8").read() for v in V}
def strict(m):  # MSVC stamps objects otherwise
    if not WIN: return m
    return re.sub(rf"(?m)^\[configs\.{cfg}\]\n", f'[configs.{cfg}]\ndeterminism = "strict"\n', m) if f"[configs.{cfg}]" in m else m + f'\n[configs.{cfg}]\ndeterminism = "strict"\n'
def manifest(v, t): open(os.path.join(W[v], "cmakeplus.toml"), "w", encoding="utf-8", newline="\n").write(t)
if "cache" in PARTS:
    for v in V: manifest(v, strict(plain[v]) + '\n[cache]\nbackend = "cmakeplus"\n')
    ce = {v: dict(CMAKEPLUS_CACHE_DIR=os.path.join(work, "cache-" + v), CMAKEPLUS_CACHE_VERIFY="0") for v in V}
    for v in V: wipe(v); t, p = build(v, ok=False, **ce[v]); rec("full build that fills the cache", v, t)
    show("full build that fills the cache"); ref = {v: outputs(v) for v in V}
    for i in range(3):
        for v in order(i):
            wipe(v); t, p = build(v, ok=False, **ce[v]); rec("full build from the cache", v, t)
            if i == 0: log(v, [l for l in p.stdout.splitlines() + p.stderr.splitlines() if l.startswith("cache:")], "steps", steps(p))
    show("full build from the cache")
    for v in V: compare(ref[v], outputs(v), v + ": cached build against the one that filled it")
    s = srcs[len(srcs) // 2]
    for i in range(5):
        for v in order(i):
            edit(v, s, lambda t: t + f"\nint zz_cached_{i}(void);\nint zz_cached_{i}(void) {{ return {i}; }}\n"); time.sleep(1.1 if tc == "msvc" else .1)
            rec("code edit in source, cache on", v, build(v, ok=False, **ce[v])[0])
    show("code edit in source, cache on")
    if heads:  # change a header, build, take it back, build: the second one is restored
        h = heads[1]; v = "new"; before = outputs(v); p = os.path.join(W[v], h); t = open(p, "rb").read()
        edit(v, h, lambda t: "\n\n" + t); build(v, ok=False, **ce[v]); clean_same(v, f"cache on, lines moved in {h}", CMAKEPLUS_CACHE_DIR=os.path.join(work, "cache-empty"))
        time.sleep(.2); open(p, "wb").write(t); build(v, ok=False, **ce[v]); compare(before, outputs(v), f"cache on, {h} taken back")
    for v in V: manifest(v, plain[v]); wipe(v); rm(os.path.join(work, "cache-" + v))
if "test" in PARTS:
    for v in V: build(v, ok=False)
    for i in range(3):
        for v in order(i):
            t, p = sh([tool[v], "test", "-c", cfg, "--no-build"], W[v], False, **env(v)); rec("test run", v, t)
            if i == 0: log(v, (p.stdout + p.stderr).splitlines()[-3:])
        if t > 200: break
    show("test run")
if "check" in PARTS:
    v = "new"; m = plain[v]
    manifest(v, strict(m))
    wipe(v); _, p = build(v, ok=False); a = outputs(v)
    if not a: log("no outputs", (p.stdout + p.stderr)[-2000:])
    clean_same(v, "two clean builds")
    for h in heads:
        users = {o for o, fs in D.items() if h in fs}
        edit(v, h, lambda t: "\n\n\n" + t); time.sleep(1.1 if tc == "msvc" else .1); t, p = build(v, ok=False)
        log(f"   {h}: read by {use[h]} objects, {steps(p)} steps, {t:.1f} s, rc {p.returncode}")
        clean_same(v, f"lines moved in {h}")
    # A header that stops compiling must fail for everyone who reads it, also through precompiled headers.
    for h in heads[:4]:
        q = os.path.join(W[v], h); t = open(q, "rb").read(); time.sleep(.1); open(q, "wb").write(t + b"\n#error zz\n")
        _, p = build(v, ok=False); o = p.stdout + p.stderr
        n = len({l for l in o.splitlines() if "FAILED" in l}); log(f"CHECK {name} {tc} {cfg} | #error in {h} | {'SAME' if p.returncode else 'DIFFERENT'} rc {p.returncode}, {n} of {use[h]} readers failed")
        time.sleep(.1); open(q, "wb").write(t); _, p = build(v, ok=False)
        if p.returncode != failed[v]: log("UNEXPECTED rc after taking back", h, err(p))
    clean_same(v, "after the errors")
json.dump(R, open(os.path.join(work, "result.json"), "w"), indent=1)
