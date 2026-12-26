"""Temporary: times small-edit rebuilds on Windows. measure.py <part> <toolchain> <src> <work> <version,...>"""
import os, re, shutil, statistics, subprocess, sys, time
part, tc, src, work, versions = sys.argv[1:6]
src, work = map(os.path.abspath, (src, work))
versions = versions.split(",")
exe = lambda v: os.path.join(src, "bin-" + v, "cmakeplus.exe")
COPY = ["cmakeplus.toml","src","tests/unit","tests/manifest","third_party/blake3","third_party/catch2","third_party/flamegrapher","third_party/tomlplusplus","third_party/zstd"]
sys.path.insert(0, os.path.join(src, "bench", "harness"))
REPS = int(os.environ.get("REPS", "5"))
def sh(cmd, cwd=None, env=None, ok=True):
    t = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
    dt = time.perf_counter() - t
    if p.returncode and ok: print("FAILED", cmd, p.returncode, (p.stdout + p.stderr)[-3000:], flush=True)
    return dt, p.stdout + p.stderr
def vcenv():
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
    out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
    return {k.upper(): v for k, v in (l.split("=",1) for l in out.splitlines() if "=" in l)}
env = dict(os.environ, CMAKEPLUS_TOOLCHAIN=tc)
if tc == "cmakeplus-clang": sh([exe(versions[-1]), "toolchain", "install"], cwd=src, env=env)
n = 0
def edit(root, rel, kind):
    global n; n += 1
    inline = "inline " if rel.endswith(("h", "hpp")) else ""
    text = f"\n// edit {n}\n" if kind == "comment" else f"\n{inline}int benchmark_edit_{n}() {{ return {n}; }}\n"
    with open(os.path.join(root, rel), "a", encoding="utf-8", newline="\n") as f: f.write(text)
def steps(log, before):
    rows = {}
    with open(log, encoding="utf-8") as f:
        f.seek(before)
        for l in f:
            a = l.rstrip("\n").split("\t")
            if len(a) == 5: rows[(a[0], a[1], a[4])] = a[3]
    return [(int(a), int(b), o) for (a, b, _), o in rows.items()]
class Plus:
    def __init__(s, v, root, cfg="debug"): s.name, s.exe, s.root, s.cfg = v, exe(v), root, cfg; s.log = os.path.join(root, "out", cfg, ".ninja_log")
    def build(s, extra=()): return sh([s.exe, *extra, "build", "-c", s.cfg], cwd=s.root, env=env)
class Ninja:
    def __init__(s, name, root, b, e): s.name, s.root, s.b, s.env = name, root, b, e; s.ninja = os.path.join(src, "bin-" + versions[0], "ninja.exe"); s.log = os.path.join(b, ".ninja_log")
    def build(s, extra=()): return sh([s.ninja, "-C", s.b], env=s.env)
def compare(title, tools, edits):
    for t in tools: print(f"full {t.name}: {t.build()[0]:.1f}s", flush=True)
    for label, rel, kind in edits:
        times = {t.name: [] for t in tools}; shown = {}
        for rep in range(3 if part == 'self' and 'wide' in label else REPS):
            for t in tools:
                t.build(); 
                if kind: edit(t.root, rel, kind)
                time.sleep(1.3)  # not the wait for a new second of the MSVC objects
                before = os.path.getsize(t.log)
                dt, out = t.build(("--log=debug",)); times[t.name].append(dt * 1000)
                if rep == 1: shown[t.name] = (steps(t.log, before), re.findall(r"time: (.*?) (\d+) us", out))
        print(f"RESULT {title} | {label} | " + " | ".join(f"{k} {statistics.median(v):.0f} ({min(v):.0f})" for k, v in times.items()), flush=True)
        for k, (rows, ph) in shown.items():
            print(f"    {k}: " + ", ".join(f"{a} {int(b)/1000:.1f}" for a, b in ph))
            for a, b, o in sorted(rows)[:20]: print(f"        {a:6}-{b:<6} {b-a:5} ms  {o}")
        sys.stdout.flush()
def selfproject():
    tools = []
    for v in versions:
        root = os.path.join(work, "self-" + v)
        for r in COPY:
            s, d = os.path.join(src, r), os.path.join(root, r)
            shutil.copytree(s, d) if os.path.isdir(s) else (os.makedirs(os.path.dirname(d), exist_ok=True), shutil.copy2(s, d))
        tools.append(Plus(v, root))
    print(sh([tools[-1].exe, "doctor"], cwd=tools[-1].root, env=env)[1])
    compare(f"self {tc}", tools, [("nothing", None, None), ("comment in a source", "src/fp/path.cpp", "comment"), ("code in a source of one program", "src/cli/main.cpp", "code"),
        ("code in a library source (13 links)", "src/fp/path.cpp", "code"), ("comment in a wide header", "src/diag/include/cmakeplus/diag/error.hpp", "comment")])
    return tools
def synthetic():
    import gen_synthetic
    info = gen_synthetic.generate(os.path.join(work, "gen"), 20, 50, 10, 3, True)
    roots = {}
    for k in [*versions, "cmake", "meson"]: roots[k] = os.path.join(work, "syn-" + k); shutil.copytree(os.path.join(work, "gen"), roots[k])
    tools = [Plus(v, roots[v]) for v in versions]
    e = vcenv()
    if tc != "msvc":
        d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang") if tc == "cmakeplus-clang" else r"C:\Program Files\LLVM\bin"
        if tc == "cmakeplus-clang": d = os.path.join(d, sorted(os.listdir(d))[-1], "bin")
        e["CC"] = e["CXX"] = os.path.join(d, "clang-cl.exe").replace("\\", "/"); e["PATH"] = d + ";" + e["PATH"]
        if os.path.exists(os.path.join(d, "lld-link.exe")): e["CC_LD"] = e["CXX_LD"] = "lld-link"
    e["NINJA"] = os.path.join(src, "bin-" + versions[0], "ninja.exe")
    b = os.path.join(roots["cmake"], "b"); _, out = sh(["cmake", "-S", roots["cmake"], "-B", b, "-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=" + e["NINJA"], "-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_POLICY_DEFAULT_CMP0141=NEW", "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded"], env=e)
    tools.append(Ninja("cmake", roots["cmake"], b, e))
    b = os.path.join(roots["meson"], "b"); _, out = sh(["meson", "setup", b, roots["meson"], "--buildtype=debug"], env=e); print(out[-900:])
    tools.append(Ninja("meson", roots["meson"], b, e))
    compare(f"synthetic {tc}", tools, [("nothing", None, None), ("comment in a source", info["leaf_source"], "comment"), ("code in a source", info["leaf_source"], "code"), ("code in the first library", info["core_source"], "code"),
        ("comment in a wide header", info["wide_header"], "comment"), ("code in a narrow header", info["narrow_header"], "code")])
    return tools
tools = selfproject() if part == "self" else synthetic()
x = os.path.join(os.path.dirname(os.path.abspath(__file__)), "exp.py")
if os.path.exists(x) and os.environ.get("EXP"):
    e = vcenv(); exec(compile(open(x, encoding="utf-8").read(), x, "exec"))
