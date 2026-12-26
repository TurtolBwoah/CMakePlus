# Temporary: where MSVC release compiles spend their time, and what changes it.
import collections, ctypes, os, re, shutil, subprocess, sys, tempfile, time
from ctypes import wintypes
from concurrent.futures import ThreadPoolExecutor
part, work, TC = sys.argv[1], os.path.abspath(sys.argv[2]), sys.argv[3]
src = os.getcwd(); os.makedirs(work, exist_ok=True); save = os.path.join(src, "save"); os.makedirs(save, exist_ok=True)
exe, ninja = (os.path.join(src, "bins", x + ".exe") for x in ("cmakeplus", "ninja"))
COPY = ["cmakeplus.toml","src","tests/unit","tests/manifest","third_party/blake3","third_party/catch2","third_party/flamegrapher","third_party/tomlplusplus","third_party/zstd","third_party/ninja/src"]
k32 = ctypes.WinDLL("kernel32")
def cpu(p):
    f = [wintypes.FILETIME() for _ in range(4)]
    k32.GetProcessTimes(wintypes.HANDLE(int(p._handle)), *[ctypes.byref(x) for x in f])
    return sum((x.dwHighDateTime << 32 | x.dwLowDateTime) for x in f[2:]) / 1e7
def sh(cmd, cwd=None, env=None, ok=True, show=False):
    t = time.perf_counter()
    p = subprocess.Popen(cmd, cwd=cwd, env=env or E, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    o = p.communicate()[0].decode("utf-8", "replace"); dt = time.perf_counter() - t; c = cpu(p)
    if (p.returncode and ok) or show: print("$", str(cmd)[:300], "->", p.returncode, o[-3000:], flush=True)
    return dt, c, p.returncode, o
def vcenv():
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
    out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
    return dict(l.split("=",1) for l in out.splitlines() if "=" in l)
E = {**os.environ, "CMAKEPLUS_TOOLCHAIN": "msvc"}; E = {**vcenv(), "CMAKEPLUS_TOOLCHAIN": TC}
print("TMP", E["TMP"], "cpus", os.cpu_count())
def logrows(path):
    r = {}
    for l in open(path, encoding="utf-8").read().splitlines():
        if l.startswith("#"): continue
        a, b, _, out, h = l.split("\t"); r.setdefault((int(a), int(b), h), out)
    return sorted((a, b, o) for (a, b, _), o in r.items())
def timeline(label, dt, path):
    rs = logrows(path); end = max(b for _, b, _ in rs)
    kind = lambda o: "pch" if o.endswith(".pch") or "/pch/" in o else os.path.splitext(o)[1]
    k = collections.defaultdict(lambda: [0, 0])
    for a, b, o in rs: k[kind(o)][0] += b - a; k[kind(o)][1] += 1
    busy = [0] * (end // 1000 + 1)
    for a, b, _ in rs:
        for s in range(a // 1000, b // 1000 + 1): busy[s] += max(0, min(b, (s + 1) * 1000) - max(a, s * 1000)) / 1000
    print(f"RESULT {label}: wall {dt:.1f}s ninja {end/1000:.1f} idle core-s {sum(max(0, 4 - x) for x in busy):.1f} | " + " | ".join(f"{x} {v[0]/1000:.1f}s/{v[1]}" for x, v in sorted(k.items())))
    print("   busy/5s", " ".join(f"{sum(busy[i:i+5])/5:.1f}" for i in range(0, len(busy), 5)))
    for a, b, o in sorted(rs, key=lambda r: r[0] - r[1])[:12]: print(f"   top {(b-a)/1000:.1f}s at {a/1000:.1f} {o}")
    for a, b, o in rs:
        if kind(o) == "pch": print(f"   pch {(b-a)/1000:.1f}s at {a/1000:.1f} {o}")
    sys.stdout.flush(); shutil.copy(path, os.path.join(save, label.replace(" ", "-") + ".ninja_log"))
def warm():
    w = os.path.join(work, "warm"); os.makedirs(w); open(os.path.join(w, "main.cpp"), "w").write("#include <vector>\nint main() {}\n")
    open(os.path.join(w, "cmakeplus.toml"), "w").write('format = 1\n[project]\nname = "w"\n[target.w]\ntype = "executable"\nsources = ["main.cpp"]\n')
    sh([exe, "build", "-c", "release"], cwd=w)
def clean(root):
    for d in ("out", ".cmakeplus"): shutil.rmtree(os.path.join(root, d, "release"), ignore_errors=True)
def commands(root):
    cs = subprocess.run([ninja, "-f", "out/release/build.ninja", "-t", "commands"], cwd=root, capture_output=True, text=True, env=E).stdout.splitlines()
    cs = [c for c in cs if " /c " in c and re.search(r"cl(\.exe)?\"? ", c)]
    return [c.split(" -- ", 1)[-1] for c in cs]
obj = lambda c: re.search(r'/Fo"?([^" ]+)', c)[1]
def passes(root, label, cc, edit=lambda c: c, env=None, jobs=4):
    ps = [c for c in cc if "/Yc" in c]; us = [c for c in cc if "/Yc" not in c]
    t0 = time.perf_counter()
    with ThreadPoolExecutor(jobs) as ex:
        rp = list(ex.map(lambda c: sh(edit(c), cwd=root, env=env, ok=False), ps)); t1 = time.perf_counter()
        ru = list(ex.map(lambda c: sh(edit(c), cwd=root, env=env, ok=False), us)); t2 = time.perf_counter()
    bad = [r for r in rp + ru if r[2]]
    size = sum(os.path.getsize(os.path.join(root, obj(c))) for c in us)
    print(f"EXP {label}: pch {t1-t0:.1f}s cpu {sum(r[1] for r in rp):.1f} | compiles wall {t2-t1:.1f}s cpu {sum(r[1] for r in ru):.1f} obj {size/1e6:.1f}MB" + (f" FAILED {len(bad)} {bad[0][3][-500:]}" if bad else ""), flush=True)
    return ps, rp, us, ru
def split(root, label, cc):  # front end / back end
    ps, rp, us, ru = passes(root, label + " Bt+", cc, lambda c: c.replace(" /c ", " /Bt+ /c "))
    rows = []
    for c, r in zip(ps + us, rp + ru):
        t = {k.lower(): float(v) for k, v in re.findall(r"time\([^)]*\\(c1xx|c1|c2)\.dll\)=([\d.]+)s", r[3], re.I)}
        rows.append((t.get("c1xx", 0) + t.get("c1", 0), t.get("c2", 0), r[0], obj(c)))
    print(f"SPLIT {label}: front {sum(r[0] for r in rows):.1f}s back {sum(r[1] for r in rows):.1f}s process wall {sum(r[2] for r in rows):.1f}s of {len(rows)}")
    for f, b, w, o in sorted(rows, key=lambda r: -r[1])[:12]: print(f"   back {b:.1f} front {f:.1f} wall {w:.1f} {o}")
    if not any(r[1] for r in rows): print(ru[0][3][-600:])
    q = [c for c in us if any(o == obj(c) for _, _, _, o in sorted(rows, key=lambda r: -r[1])[2:5])]
    for c in q:
        n = os.path.basename(obj(c))
        o = sh(c.replace(" /c ", " /d2cgsummary /Bt+ /c ").replace(" /showIncludes", ""), cwd=root)[3]
        open(os.path.join(save, f"{label}-{n}-cg.txt"), "w", encoding="utf-8").write(o); print("CG", n, o[:3500])
        o = sh(c.replace(" /c ", " /d1reportTime /c ").replace(" /showIncludes", ""), cwd=root)[3]
        open(os.path.join(save, f"{label}-{n}-front.txt"), "w", encoding="utf-8").write(o)
add = lambda f: (lambda c: c.replace(" /c ", f" {f} /c "))
rm = lambda *fs: (lambda c: __import__("functools").reduce(lambda s, f: s.replace(" " + f, ""), fs, c))
def total(root, label, cc):  # front end time by header, class and function, over all compiles
    us = [c for c in cc if "/Yc" not in c]
    with ThreadPoolExecutor(4) as ex: rs = list(ex.map(lambda c: sh(c.replace(" /c ", " /d1reportTime /c ").replace(" /showIncludes", ""), cwd=root, ok=False), us))
    with open(os.path.join(save, label + "-front-all.txt"), "w", encoding="utf-8") as f:
        for c, r in zip(us, rs): f.write("=== " + obj(c) + "\n" + r[3].replace("\r", "") + "\n")
    with ThreadPoolExecutor(4) as ex: rs = list(ex.map(lambda c: sh(c.replace(" /c ", " /d2cgsummary /Bt+ /c ").replace(" /showIncludes", ""), cwd=root, ok=False), us))
    with open(os.path.join(save, label + "-cg-all.txt"), "w", encoding="utf-8") as f:
        for c, r in zip(us, rs): f.write("=== " + obj(c) + "\n" + r[3].replace("\r", "") + "\n")
    open(os.path.join(save, label + "-commands.txt"), "w", encoding="utf-8").write("\n".join(cc))
    shutil.make_archive(os.path.join(save, label + "-objs"), "zip", os.path.join(root, "out", "release", "obj"))
def startup(root, cc):
    c = next(c for c in cc if "/Yu" in c); s = re.search(r" /c (\S+)", c)[1]
    e = os.path.join(root, "empty.cpp"); open(e, "w").write("int f() { return 1; }\n")
    c = c.replace(" /c " + s, " /c empty.cpp").replace(obj(c), "empty.obj")
    nopch = re.sub(r" /(Yu|Fp|FI)\S+", "", c)
    for n, x in (("pch", c), ("no pch", nopch), ("no pch Zs", nopch.replace(" /c ", " /Zs /c ")), ("pch no showIncludes", c.replace(" /showIncludes", "")), ("pch Bt+", c.replace(" /c ", " /Bt+ /c ")), ("cl alone", c.split('"')[1])):
        r = [sh(x, cwd=root, ok=False) for _ in range(9)]
        print(f"STARTUP {n}: wall {sorted(y[0] for y in r)[4]*1000:.0f}ms cpu {sorted(y[1] for y in r)[4]*1000:.0f}ms", r[0][3][-500:] if "Bt" in n else "", flush=True)
if TC == "cmakeplus-clang": sh([exe, "toolchain", "install"])
print("defender", sh(["powershell", "-c", "(Get-MpPreference).DisableRealtimeMonitoring; Get-Process | sort CPU -desc | select -first 8 | ft Name,CPU; (Get-CimInstance Win32_Processor).Name"], ok=False)[3])
warm()
if part == "self":
    root = os.path.join(work, "self")
    for r in COPY:
        s, d = os.path.join(src, r), os.path.join(root, r)
        if os.path.isdir(s): shutil.copytree(s, d)
        else: os.makedirs(os.path.dirname(d), exist_ok=True); shutil.copy2(s, d)
    name = "self"
else:
    url, tag, opts = {"rocksdb": ("facebook/rocksdb", "v8.9.1", ["-DWITH_TESTS=OFF", "-DWITH_GFLAGS=OFF", "-DFAIL_ON_WARNINGS=OFF", "-DWITH_BENCHMARK_TOOLS=OFF", "-DPORTABLE=1"]),
      "protobuf": ("protocolbuffers/protobuf", "v21.12", ["-Dprotobuf_BUILD_TESTS=OFF"]), "fmt": ("fmtlib/fmt", "11.2.0", []), "flatbuffers": ("google/flatbuffers", "v2.0.8", []),
      "spdlog": ("gabime/spdlog", "v1.15.3", ["-DSPDLOG_BUILD_TESTS=ON", "-DSPDLOG_FETCH_TESTS=OFF", "-DSPDLOG_BUILD_EXAMPLE=ON", "-DSPDLOG_BUILD_SHARED=OFF", "-DSPDLOG_BUILD_TESTS=OFF"]),
      "abseil": ("abseil/abseil-cpp", "20250127.1", ["-DABSL_PROPAGATE_CXX_STD=ON", "-DCMAKE_CXX_STANDARD=17", "-DBUILD_TESTING=OFF"])}[part]
    CC = "cl" if TC == "msvc" else "C:/Program Files/LLVM/bin/clang-cl.exe"
    if TC == "cmakeplus-clang":
        sh([exe, "toolchain", "install"]); d = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang"); CC = os.path.join(d, os.listdir(d)[0], "bin", "clang-cl.exe").replace("\\", "/")
    name = part; root = os.path.join(work, name); subprocess.run(["git", "clone", "-q", "--depth", "1", "-b", tag, "https://github.com/" + url, root], check=True)
    if name == "protobuf":
        for f in ("protoc", "libprotobuf-lite", "libprotobuf", "libprotoc"):
            q = os.path.join(root, "cmake", f + ".cmake"); t = open(q).read(); open(q, "w").write(t.replace("${protobuf_version_rc_file}", ""))
    b = os.path.join(root, "b-release")
    sh(["cmake", "-S", root, "-B", b, "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_COMPILER=" + CC, "-DCMAKE_CXX_COMPILER=" + CC, "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", *opts])
    sh([exe, "import", "cmake", b, "--force", "-o", os.path.join(root, "cmakeplus.toml")], cwd=root)

E["CMAKEPLUS_TOOLCHAIN"] = TC
old = os.path.join(src, "bins", "old.exe"); VS = (("old", old), ("new", exe))
if part == "self":
    b = os.path.join(work, "bench"); os.makedirs(b)
    for n in range(5): open(os.path.join(b, f"s{n}.cpp"), "w").write(f"""#include <format>\n#include <string>\n#include <chrono>\n#include <cstdio>
std::string f{n}(int i, double d, const char* s) {{ return std::format("{{}} {{:>8}} {{:.3f}} {{}}", i, i * {n}, d, s); }}
void g{n}(std::string& o, int i) {{ std::format_to(std::back_inserter(o), "{{}}-{{:x}};", i, i); }}
""" + ("" if n else """int main() { auto t = std::chrono::steady_clock::now(); std::size_t z = 0; std::string o;
for (int i = 0; i < 6000000; ++i) { z += f0(i, i * 0.5, "abc").size(); o.clear(); g0(o, i); z += o.size(); }
std::printf("%zu bytes %.3f s\\n", z, std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count()); }
"""))
    open(os.path.join(b, "cmakeplus.toml"), "w").write('format = 1\n[project]\nname = "b"\ncxx_std = "c++20"\n[defaults]\nstd_pch = true\n[target.b]\ntype = "executable"\nsources = ["*.cpp"]\n')
    for vn, x in VS:
        clean(b); sh([x, "build", "-c", "release"], cwd=b); t = os.path.join(work, vn + "-b.exe"); shutil.copy(os.path.join(b, "out/release/bin/b.exe"), t)
    for i in range(5): print("RESULT BENCH", *[vn + " " + sh([os.path.join(work, vn + "-b.exe")])[3].strip() for vn, _ in VS])
for cfg in ("release", "debug") if part == "self" else ("release",):
  for rep in range(2 if part == "self" else 3):
    for vn, x in VS[::1 if rep % 2 else -1]:
        for d in ("out", ".cmakeplus"): shutil.rmtree(os.path.join(root, d, cfg), ignore_errors=True)
        r = sh([x, "build", "-c", cfg, "--keep-going"], cwd=root); timeline(f"{name} {TC} {cfg} {vn} rep{rep}", r[0], os.path.join(root, "out", cfg, ".ninja_log"))
        if rep == 0:
            bins = os.path.join(root, "out", cfg, "bin"); print(f"RESULT {vn} exe bytes", sum(os.path.getsize(os.path.join(bins, f)) for f in (os.listdir(bins) if os.path.isdir(bins) else ()) if f.endswith(".exe")))
        if vn == "new" and rep == 0 and part == "self": print("RESULT tests", sh([x, "test", "-c", cfg], cwd=root, ok=False)[3][-700:])
if part == "self": sys.exit()
if part == "fmt" and TC == "msvc":
    inc = [d for d in E["INCLUDE"].split(";") if "MSVC" in d or "ucrt" in d]; print(inc); hits = collections.Counter()
    for d in inc:
        for r, _, fs in os.walk(d):
            for f in fs:
                t = open(os.path.join(r, f), encoding="utf-8", errors="replace").read()
                for m in re.findall(r"^[ \t]*#[ \t]*(?:el)?if.*?\b(_GLIBCXX_\w+|_LIBCPP_\w+|_FILE_OFFSET_BITS|_LARGEFILE\w*|_TIME_BITS|_POSIX_\w*|_XOPEN_\w*|_FORTIFY_SOURCE|__STDC_WANT_\w+)", t, re.M): hits[(m, f)] += 1
    print("MACROS", hits)
if TC == "msvc":  # what surrounds the passes: Bt+ stamps are QueryPerformanceCounter, as perf_counter is
    E["CMAKEPLUS_TOOLCHAIN"] = "msvc"; cc = [c.replace(" /c ", " /Bt+ /c ") for c in commands(root) if "/Yc" not in c][:80]
    def one(c):
        a = time.perf_counter_ns() / 1e9; o = sh(c, cwd=root, ok=False); b = time.perf_counter_ns() / 1e9
        st = [(float(x) / 1e7, float(y) / 1e7) for x, y in re.findall(r"< (\d+) - (\d+) >", o[3])]
        return (st[0][0] - a, st[0][1] - st[0][0], st[1][0] - st[0][1], st[1][1] - st[1][0], b - st[1][1], o[1], b - a, obj(c)) if len(st) == 2 else None
    for jobs in (4, 1):
        with ThreadPoolExecutor(jobs) as ex: rs = [r for r in ex.map(one, cc) if r]
        print(f"GAPS {name} jobs {jobs} n {len(rs)}: before {sum(r[0] for r in rs):.1f} front {sum(r[1] for r in rs):.1f} between {sum(r[2] for r in rs):.1f} back {sum(r[3] for r in rs):.1f} after {sum(r[4] for r in rs):.1f} cpu {sum(r[5] for r in rs):.1f} wall {sum(r[6] for r in rs):.1f}")
        for r in sorted(rs, key=lambda r: -r[4])[:5]: print("   ", *[f"{x:.2f}" for x in r[:7]], r[7])
