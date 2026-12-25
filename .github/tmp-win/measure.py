import collections, os, re, shutil, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
part, tc, src, work = sys.argv[1:5]
src, work = map(os.path.abspath, (src, work))
os.makedirs(work, exist_ok=True)
BIN = os.path.join(src, "bins", "bin-new") if os.path.isdir(os.path.join(src, "bins", "bin-new")) else os.path.join(src, "bins")
exe, ninja = (os.path.join(BIN, x + ".exe") for x in ("cmakeplus", "ninja"))
msvc = tc == "msvc"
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
def build(root, name, top=0, quiet=False, cfg="release"):
    dt, p = sh([exe, "build", "-c", cfg], cwd=root, env=E)
    txt = [l for l in (p.stdout + p.stderr).splitlines() if "unity" in l or "warning" in l]
    if txt and not quiet: print("\n".join(txt)[:1200])
    try: summary(f"{name} rc {p.returncode}", dt, os.path.join(root, "out", cfg, ".ninja_log"), top)
    except Exception as x: print("RESULT", name, dt, p.returncode, x)
    return p
if part == "self":
    root = copy(); sh([exe, "doctor"], cwd=root, env=E, show=True)
    V = [("base", ""), ("unity", "unity = { enabled = true }"), ("nodebug", 'debug_info = "none"'), ("unity8", "unity = { enabled = true, batch = 8 }")]
    for rep in range(2):
        for n, x in V:
            manifest(root, x); clean(root); build(root, f"self {tc} {n} first", 8 if rep == 0 else 0)
            if n.startswith("unity"):
                for d in ("obj", "bin", "lib"): shutil.rmtree(os.path.join(root, "out", "release", d), ignore_errors=True)
                t0 = open(os.path.join(root, "out/release/.ninja_log")).read().count("\n")
                os.remove(os.path.join(root, "out/release/.ninja_log")); build(root, f"self {tc} {n} again", 0, True)
elif part == "flags":
    root = copy(); build(root, "self base")
    cmds = subprocess.run([ninja, "-f", "out/release/build.ninja", "-t", "commands"], cwd=root, capture_output=True, text=True).stdout.splitlines()
    cmds = [c.split(" -- ", 1)[-1] for c in cmds]
    links = [c for c in cmds if re.search(r'(lld-)?link(\.exe)?"? /nologo @', c)]
    cc = [c for c in cmds if " /c " in c and "/TP" in c and "third_party" not in c]
    pchs = [c for c in cc if "/Yc" in c]; cc = [c for c in cc if "/Yu" in c]
    print(len(cc), "compiles", len(pchs), "pch", len(links), "links"); print(cc[0]); print(pchs[0]); print(links[-1:])
    obj = lambda c: os.path.join(root, re.search(r'/Fo"?([^" ]+)', c)[1])
    def run(name, edit=lambda c: c, ledit=lambda t: t):
        t0 = time.perf_counter()
        with ThreadPoolExecutor(4) as ex: rp = list(ex.map(lambda c: sh(edit(c), cwd=root, env=E, ok=False), pchs))
        t1 = time.perf_counter()
        with ThreadPoolExecutor(4) as ex: rs = list(ex.map(lambda c: sh(edit(c), cwd=root, env=E, ok=False), cc))
        t2 = time.perf_counter()
        bad = [r[1] for r in rp + rs if r[1].returncode]
        size = sum(os.path.getsize(obj(c)) for c in cc + pchs)
        lt = []; 
        for c in links:
            rsp = os.path.join(root, re.search(r'@"?([^" ]+)', c)[1]); raw = open(rsp, "rb").read()
            t = ledit(raw.decode("utf-16")); open(rsp, "wb").write(t.encode("utf-16"))
            lt.append(sh(c, cwd=root, env=E, ok=True)[0]); open(rsp, "wb").write(raw)
        out = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, "out/release/bin")) for f in fs]
        s = lambda e: sum(os.path.getsize(f) for f in out if f.endswith(e)) / 1e6
        print(f"EXP {tc} {name}: pch {t1-t0:.1f}s compile wall {t2-t1:.1f}s obj {size/1e6:.0f}MB links {sum(lt):.2f}s exe {s('.exe'):.2f}MB pdb {s('.pdb'):.1f}MB" + (f" FAILED {len(bad)} {(bad[0].stdout + bad[0].stderr)[-600:]}" if bad else ""), flush=True)
    add = lambda f: (lambda c: c.replace(" /c ", f" {f} /c "))
    if msvc:
        V = [("base",), ("Zc:inline", add("/Zc:inline")), ("Zo-", add("/Zo-")), ("Zc:throwingNew", add("/Zc:throwingNew")), ("base, link cgthreads8 no ICF", lambda c: c, lambda t: t.replace("/OPT:ICF", "/OPT:NOICF")), ("no Z7", lambda c: c.replace(" /Z7", ""))]
    else:
        V = [("base",), ("pch-debuginfo", add("/clang:-fpch-debuginfo")), ("pch-debuginfo+codegen", lambda c: add("/clang:-fpch-debuginfo /clang:-fpch-codegen")(c) if "/Yc" in c else c), ("line tables", lambda c: c.replace("/Z7", "-gline-tables-only")), ("no inline line tables", add("-gno-inline-line-tables")), ("no Z7", lambda c: c.replace(" /Z7", "")), ("ghash", add("-gcodeview-ghash"))]
    for rep in range(2):
        for v in V: run(*v)
elif part == "lto":
    root = copy()
    for kind_ in ("thin",) if msvc else ("thin", "full"):
        manifest(root, f'lto = "{kind_}"'); clean(root); build(root, f"self {tc} lto {kind_}", 14)
        bn = os.path.join(root, "out/release/build.ninja"); orig = open(bn, encoding="utf-8").read()
        rsps = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, "out/release")) for f in fs if f.endswith(".rsp")]
        def links(name, depth, extra=""):
            open(bn, "w", encoding="utf-8", newline="\n").write(re.sub(r"(pool link\n  depth = )\d+", rf"\g<1>{depth}", orig))
            saved = {}
            for r in rsps:
                raw = open(r, "rb").read(); t = raw.decode("utf-16") if raw[:2] == b"\xff\xfe" else raw.decode()
                if "/SUBSYSTEM" in t and extra:
                    saved[r] = raw; open(r, "wb").write((extra + "\r\n" + t).encode("utf-16"))
            shutil.rmtree(os.path.join(root, "out/release/lto-cache"), ignore_errors=True)
            shutil.rmtree(os.path.join(root, "out/release/bin"), ignore_errors=True)
            lg = os.path.join(root, "out/release/.ninja_log"); n = len(open(lg).read().splitlines())
            dt, p = sh([ninja, "-f", "out/release/build.ninja"], cwd=root, env=E)
            summary(f"links {tc} {kind_} {name} rc {p.returncode}", dt, lg, 0, n)
            for r, raw in saved.items(): open(r, "wb").write(raw)
        for rep in range(2):
            links("depth 1", 1); links("depth 2", 2); links("depth 3", 3); links("depth 4", 4)
            if msvc:
                for d, t in ((1, 8), (2, 2), (4, 1), (4, 2)): links(f"depth {d} cgthreads {t}", d, f"/CGTHREADS:{t}")
            elif kind_ == "thin": links("depth 4 jobs 1", 4, "/opt:lldltojobs=1"); links("depth 2 jobs 2", 2, "/opt:lldltojobs=2")
        open(bn, "w", encoding="utf-8", newline="\n").write(orig)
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
        sh([exe, "import", "cmake", b, "--force", "-o", os.path.join(r, "cmakeplus.toml")], cwd=r, env=E, show=True)
        print(re.findall(r"\[configs.*?(?=\n\[target)", open(os.path.join(r, "cmakeplus.toml"), encoding="utf-8").read(), re.S)[:1])
        for rep in range(3):
            sh([ninja, "-C", b, "-t", "clean"], env=E); lg = os.path.join(b, ".ninja_log")
            if os.path.exists(lg): os.remove(lg)
            t, p = sh([ninja, "-C", b], env=E); summary(f"import {name} cmake", t, lg)
            for vn, x in (("cmake+", ""), ("cmake+ unity", "unity = { enabled = true }")):
                manifest(r, x); clean(r); build(r, f"import {name} {vn}", 3 if rep == 0 else 0, rep > 0)
