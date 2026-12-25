"""Temporary: where lld-link spends its time, and what -gcodeview-ghash gains."""
import os, re, shutil, subprocess, time
from concurrent.futures import ThreadPoolExecutor
src = os.path.abspath("."); root = r"D:\w\self"
plus, ninja = (os.path.join(src, "bin-new", x) for x in ("cmakeplus.exe", "ninja.exe"))
for r in ["cmakeplus.toml","src","tests/unit","tests/manifest","third_party/blake3","third_party/catch2","third_party/flamegrapher","third_party/tomlplusplus","third_party/zstd"]:
    s, d = os.path.join(src, r), os.path.join(root, r)
    if os.path.isdir(s): shutil.copytree(s, d)
    else: os.makedirs(os.path.dirname(d), exist_ok=True); shutil.copy2(s, d)
env = dict(os.environ, CMAKEPLUS_TOOLCHAIN="cmakeplus-clang")
subprocess.run([plus, "toolchain", "install"], cwd=root, env=env)
print(subprocess.run([plus, "build", "-c", "debug"], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8").stdout[-300:])
vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
e = {k.upper(): v for k, v in (l.split("=",1) for l in subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout.splitlines() if "=" in l)}
cmds = [c.split(" -- ")[-1] for c in subprocess.run([ninja, "-f", "out/debug/build.ninja", "-t", "commands"], cwd=root, capture_output=True, text=True, encoding="utf-8").stdout.splitlines()]
comp = [c for c in cmds if " /c " in c]; links = [c for c in cmds if "lld-link" in c]; libs = [c for c in cmds if c not in comp and c not in links and "@" in c]
print(len(comp), len(links), len(libs)); print(comp[0]); print(links[0]); print(libs[0])
def run(c): 
    p = subprocess.run(c, cwd=root, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode: print("FAILED", c[:200], p.stdout[-500:], p.stderr[-500:])
    return p.stdout + p.stderr
def rsp(c, add):
    m = re.search(r'@("?)([^" ]+)', c); raw = open(os.path.join(root, m[2]), "rb").read()
    text = raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else raw.decode("utf-8")
    q = m[2][:-4] + "-x.rsp"; open(os.path.join(root, q), "wb").write(b"\xff\xfe" + (text + add).encode("utf-16-le"))
    return c.replace(m[2], q)
def timed(cs, j, k=5):
    v = []
    for _ in range(k):
        a = time.perf_counter()
        with ThreadPoolExecutor(j) as ex: list(ex.map(run, cs))
        v.append(time.perf_counter() - a)
    return f"{sorted(v)[k//2]*1000:.0f}"
big = next(c for c in links if "cmakeplus" in re.search(r"@\S+", c)[0].rsplit("/",1)[-1]) if any("cmakeplus" in re.search(r"@\S+", c)[0].rsplit("/",1)[-1] for c in links) else links[-1]
def report(title):
    for name, add in (("as is", ""), ("noghash", "/DEBUG:NOGHASH\r\n"), ("ghash", "/DEBUG:GHASH\r\n"), ("threads 1", "/threads:1\r\n"), ("threads 2", "/threads:2\r\n"), ("no debug", "/DEBUG:NONE\r\n"), ("pages 8K", "/pdbpagesize:8192\r\n"), ("rodata: no Brepro", "/Brepro:NO\r\n" if 0 else "")):
        vs = [rsp(c, add) for c in links]; print(f"EXP {title} | {name} | big {timed([rsp(big, add)], 1)} | all by 1 {timed(vs, 1, 3)} | by 4 {timed(vs, 4, 5)}", flush=True)
    print(run(rsp(big, "/time\r\n")))
size = lambda: sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(os.path.join(root, "out")) for f in fs if f.endswith(".obj"))
print("objects", size() / 1e6); print("EXP compile", timed([comp[-1]], 1)); report("plain")
gc = [c + " -gcodeview-ghash" for c in comp]
with ThreadPoolExecutor(4) as ex: list(ex.map(run, gc)); list(ex.map(run, libs))
print("objects", size() / 1e6); print("EXP compile", timed([gc[-1]], 1)); report("ghash objects")
