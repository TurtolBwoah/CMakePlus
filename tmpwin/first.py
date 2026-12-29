import collections, os, re, shutil, statistics, struct, subprocess, sys, tarfile, time, urllib.request
from pathlib import Path
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "bench/three-tools"))
import compare
K = str(Path(sys.argv[3]).resolve()); what, tool = sys.argv[1:3]
W = Path("C:/w"); W.mkdir(exist_ok=True)
env = dict(os.environ, KESTREL_TOOLCHAIN=tool, FLAMEGRAPHER_AUTO_INSTALL="1")

def sh(cmd, cwd=None, ok=True, inp=None, tail=3000):
    t = time.perf_counter()
    p = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, input=inp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    t = time.perf_counter() - t
    out = p.stdout.decode("utf-8", "replace")
    if p.returncode and ok:
        print("FAILED", cmd, p.returncode, "\n", out[:tail], "\n...\n", out[-tail:]); sys.exit(1)
    return t, out, p.returncode

def get(url, name):
    f = W / name
    if not f.exists():
        f.write_bytes(urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})).read())
        with tarfile.open(f) as t: t.extractall(W, filter="fully_trusted")

def project():
    if what == "self":
        d = W / "self"
        shutil.copytree(HERE.parent, d, ignore=shutil.ignore_patterns("build", "out", ".git", ".kestrel", "tool"))
        return d, d / "src/diag/render.cpp"
    if what == "abseil":
        deb = "https://deb.debian.org/debian/pool/main/"
        get(deb + "a/abseil/abseil_20240722.0.orig.tar.gz", "a.tgz"); get(deb + "g/googletest/googletest_1.16.0.orig.tar.gz", "g.tgz")
        d = next(W.glob("abseil-*")); g = next(p for p in W.glob("googletest-*"))
        sh(["cmake", "-S", d, "-B", W / "cm", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_CXX_STANDARD=17", "-DABSL_BUILD_TESTING=ON",
            "-DABSL_BUILD_TEST_HELPERS=ON", f"-DABSL_LOCAL_GOOGLETEST_DIR={g.as_posix()}", "-DBUILD_TESTING=ON"])
        print(sh([K, "-C", d, "import", "cmake", W / "cm", "--force"])[1][-600:])
        return d, d / "absl/base/internal/raw_logging.cc"
    d = compare.fetch("protobuf", W)
    sh(["cmake", "-S", d, "-B", W / "cm", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Debug", *compare.PROJECTS["protobuf"]["cmake"]])
    print(sh([K, "-C", d, "import", "cmake", W / "cm", "--force"])[1][-600:])
    return d, d / "src/google/protobuf/descriptor.cc"

def set_mode(d, mode):
    f = d / "kestrel.toml"; s = f.read_text(encoding="utf-8")
    if re.search(r"(?m)^link_mode = ", s): s = re.sub(r'(?m)^link_mode = "\w+"', f'link_mode = "{mode}"', s)
    elif "[configs.debug]\n" in s: s = s.replace("[configs.debug]\n", f'[configs.debug]\nlink_mode = "{mode}"\n')
    else: s += f'\n[configs.debug]\nlink_mode = "{mode}"\n'
    f.write_text(s, encoding="utf-8")

def coff_writable_comdats(p):
    d = p.read_bytes()
    big = d[:4] == b"\0\0\xff\xff"
    n, symat, nsym, secat = (struct.unpack_from("<III", d, 44) + (56,)) if big else (*struct.unpack_from("<H", d, 2), *struct.unpack_from("<II", d, 8), 20)
    ss = 20 if big else 18; strs = symat + nsym * ss; secs = []
    for i in range(n):
        fl, = struct.unpack_from("<I", d, secat + i * 40 + 36); secs.append([fl, d[secat + i * 40:secat + i * 40 + 8].rstrip(b"\0"), 0, False])
    i = 0; out = set()
    while i < nsym:
        a = symat + i * ss
        num, = struct.unpack_from("<i" if big else "<h", d, a + 12); cls, aux = d[a + ss - 2], d[a + ss - 1]
        i += 1 + aux
        if num <= 0: continue
        s = secs[num - 1]
        if cls == 3 and aux and not s[3]: s[2] = d[a + ss + 14]; s[3] = True; continue
        if cls != 2 or not (s[0] & 0x1000) or not (s[0] & 0x80000000) or s[2] in (1, 5): continue
        nm = d[a:a + 8]
        if nm[:4] == b"\0\0\0\0": o = strs + struct.unpack_from("<I", nm, 4)[0]; nm = d[o:d.index(b"\0", o)]
        out.add(nm.rstrip(b"\0").decode("latin1"))
    return out

def analyse(d):
    owners = collections.defaultdict(set)
    base = d / "out/debug/obj"
    for o in base.rglob("*.obj"):
        for s in coff_writable_comdats(o): owners[s].add(o.relative_to(base).parts[0])
    many = {s: m for s, m in owners.items() if len(m) > 1}
    print("writable COMDAT variables:", len(owners), "in several targets:", len(many))
    def group(s): return "rtti" if s.startswith("??_R") else "string" if s.startswith("??_C") else "std" if "@std@@" in s else "crt" if not s.startswith("?") or "__local_stdio" in s else "own"
    print(collections.Counter(map(group, many)))
    for s, m in [x for x in sorted(many.items()) if group(x[0]) in ("own", "crt")][:40]: print("  ", s[:150], len(m))
    for s, m in [x for x in sorted(many.items()) if group(x[0]) == "std"][:8]: print("  ", s[:150], len(m))

def component():
    d, src = project(); old = src.read_bytes()
    def text(i): return old + b"\nint kestrel_bench_probe() { return %d; }\n" % i
    for mode in ("static", "component"):
        for x in ("out", ".kestrel"): shutil.rmtree(d / x, ignore_errors=True)
        src.write_bytes(text(0)); set_mode(d, mode)
        t, out, rc = sh([K, "-C", d, "build"], ok=False)
        print(f"== {what} {tool} {mode}: full {t:.1f} s rc {rc}", out[-300:] if rc == 0 else out[-9000:], flush=True)
        if mode == "static": analyse(d)
        if rc: continue
        ts = []
        for i in range(1, 6):
            src.write_bytes(text(i)); time.sleep(1.5)
            t, out, _ = sh([K, "-C", d, "build"]); ts.append(round(t, 2))
        print(f"== {what} {tool} {mode}: edit {statistics.median(ts)} {ts} links {len(re.findall('LINK ', out))}")
        t, out, rc = sh([K, "-C", d, "test"], ok=False)
        print(f"== {what} {tool} {mode}: tests {t:.1f} s rc {rc}\n", out[-2500 if rc else -300:], flush=True)

def ahead():
    d, src = project(); old = src.read_bytes()
    sh([K, "-C", d, "build"])
    a = {"build": [], "ahead": [], "after": []}
    for i in range(1, 5):
        src.write_bytes(old + b"\nint kestrel_bench_probe() { return %d; }\n" % i); time.sleep(1.2)
        a["build"].append(round(sh([K, "-C", d, "build"])[0], 2))
        new = old + b"\nint kestrel_bench_probe() { return %d; }\n" % (100 + i)
        t, out, _ = sh([K, "-C", d, "ahead", src], inp=new); a["ahead"].append(round(t, 2))
        src.write_bytes(new); time.sleep(1.2)
        t, out2, _ = sh([K, "-C", d, "build"]); a["after"].append(round(t, 2))
    print("==", what, tool, a, out[-200:], out2[-400:])

component() if sys.argv[4] == "component" else ahead()
