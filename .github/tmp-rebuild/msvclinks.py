"""Temporary: links of MSVC."""
import os, re, shutil, subprocess, time
from concurrent.futures import ThreadPoolExecutor
src = os.path.abspath("."); root = r"D:\w\self"
plus, ninja = (os.path.join(src, "bin-new", x) for x in ("cmakeplus.exe", "ninja.exe"))
for r in ["cmakeplus.toml","src","tests/unit","tests/manifest","third_party/blake3","third_party/catch2","third_party/flamegrapher","third_party/tomlplusplus","third_party/zstd"]:
    s, d = os.path.join(src, r), os.path.join(root, r)
    if os.path.isdir(s): shutil.copytree(s, d)
    else: os.makedirs(os.path.dirname(d), exist_ok=True); shutil.copy2(s, d)
env = dict(os.environ, CMAKEPLUS_TOOLCHAIN="msvc")
print(subprocess.run([plus, "build", "-c", "debug"], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8").stdout[-300:])
vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
e = {k.upper(): v for k, v in (l.split("=",1) for l in subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout.splitlines() if "=" in l)}
cmds = [c.split(" -- ")[-1] for c in subprocess.run([ninja, "-f", "out/debug/build.ninja", "-t", "commands"], cwd=root, capture_output=True, text=True, encoding="utf-8").stdout.splitlines()]
comp = [c for c in cmds if " /c " in c]; links = [c for c in cmds if re.search(r"link\.exe\"? /nologo", c)]; libs = [c for c in cmds if c not in comp and c not in links and "@" in c]
print(len(comp), len(links), len(libs)); print(comp[0]); print(links[0]); print(libs[0])
def run(c): 
    p = subprocess.run(c, cwd=root, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode: print("FAILED", c[:200], p.stdout[-500:], p.stderr[-500:])
    return p.stdout + p.stderr

pathcpp = os.path.join(root, "src", "fp", "path.cpp")
cp = next(c for c in comp if "src/fp/path.cpp" in c); lb = next(c for c in libs if b"lib/fp.lib" in open(os.path.join(root, re.search(r'@("?)([^" ]+)', c)[2]), "rb").read().replace(b"\0", b""))
print(lb)
def rsp(c, add, tag):
    m = re.search(r'@("?)([^" ]+)', c); raw = open(os.path.join(root, m[2]), "rb").read()
    text = raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else raw.decode("utf-8")
    q = m[2][:-4] + tag + ".rsp"; open(os.path.join(root, q), "wb").write(b"\xff\xfe" + (text + add).encode("utf-16-le"))
    return c.replace(m[2], q)
n = 0
def one(c, own):
    global n; n += 1
    en = dict(e, _MSPDBSRV_ENDPOINT_=f"own{n}") if own else e
    a = time.perf_counter(); p = subprocess.run(c, cwd=root, env=en, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return time.perf_counter() - a, p.returncode, p.stdout + p.stderr
verbose = [rsp(c, "/VERBOSE:INCR\r\n", "-v") for c in links]
def round_(title, cs, j, own=False, comment=False, k=5, show=False):
    tot = []
    for i in range(k):
        with open(pathcpp, "a", newline="\n") as f: f.write(f"\nint benchmark_x{time.time_ns()}() {{ return {i}; }}\n")
        time.sleep(1.1); run(cp); run(lb)
        a = time.perf_counter()
        with ThreadPoolExecutor(j) as ex: r = list(ex.map(lambda c: one(c, own), cs))
        tot.append(time.perf_counter() - a)
    print(f"EXP {title}, {j} at a time: median {sorted(tot)[k//2]*1000:.0f} ms, last each " + " ".join(f"{x[0]*1000:.0f}" for x in r), [x[1] for x in r if x[1]], flush=True)
    if show: print(r[-1][2][-3000:])
round_("warm up", verbose, 1, k=2, show=True)
for j in (1, 2, 3, 4): round_("shared server", links, j)
round_("verbose", verbose, 4, k=2, show=True)
for j in (2, 4): round_("own server", links, j, own=True)
full = [rsp(c, "/INCREMENTAL:NO\r\n", "-f") for c in links]
for j in (1, 4): round_("full, shared server", full, j, k=3)
for j in (1, 4): round_("full, own server", full, j, own=True, k=3)
print(subprocess.run("tasklist | findstr mspdbsrv", shell=True, capture_output=True, text=True).stdout)
# Does a comment edit before (patched checksums) make link.exe start over?
def plusbuild(extra=()): 
    a = time.perf_counter(); p = subprocess.run([plus, "build", "-c", "debug", *extra], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8"); return (time.perf_counter() - a) * 1000
def steps():
    rows = {}
    for l in open(os.path.join(root, "out/debug/.ninja_log"), encoding="utf-8"):
        a = l.rstrip("\n").split("\t")
        if len(a) == 5: rows[a[3]] = int(a[1]) - int(a[0])
    return " ".join(str(v) for k, v in rows.items() if k.endswith(".ilk"))
plusbuild(); plusbuild()
for name, extra in (("jobs 4", ()), ("jobs 1", ("-j", "1")), ("jobs 2", ("-j", "2")), ("jobs 3", ("-j", "3")), ("jobs 4 again", ())):
    for comment in (0, 0, 0, 1, 0, 0):
        with open(pathcpp, "a", newline="\n") as f: f.write("\n// c\n" if comment else f"\nint benchmark_y{time.time_ns()}() {{ return 1; }}\n")
        time.sleep(1.2); print(f"EXP cmakeplus {name} {'comment' if comment else 'code'}: {plusbuild(extra):.0f} ms, links {steps()}", flush=True)
