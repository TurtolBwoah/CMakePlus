"""Ideas 28 and 27: what each flag costs, and several files per cl."""
import json, os, re, subprocess, sys, time, random, shutil
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, os.path.dirname(__file__))
import compare
project, exe = sys.argv[1], str(Path(sys.argv[2]).resolve())
work = Path("C:/w"); work.mkdir(exist_ok=True)
src = compare.fetch(project, work); p = compare.PROJECTS[project]
cm = work / "cm"
def sh(cmd, **k):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **k)
    if r.returncode: print(cmd, r.stdout[-3000:], flush=True)
    return r
sh(["cmake", "-S", str(src), "-B", str(cm), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", *p["cmake"]])
if project == "protobuf": sh(["ninja", "-C", str(cm), "libprotobuf"])
env = dict(os.environ, CMAKEPLUS_TOOLCHAIN="msvc")
sh([exe, "-C", str(src), "import", "cmake", str(cm), "--force"], env=env)
man = src / "cmakeplus.toml"; text = man.read_text(encoding="utf-8")
db = json.load(open(cm / "compile_commands.json"))
random.seed(1); random.shuffle(db); db = db[:48]
print("CMake:", db[0]["command"]); wd = db[0]["directory"]
def split(c): return [x.replace('"', '') for x in re.findall(r'(?:[^\s"]|"[^"]*")+', c)]
cl = shutil.which("cl")
out = work / "o"; out.mkdir(exist_ok=True)
def timed(cmds, envs=None, cwd=wd):
    t = time.perf_counter()
    with ThreadPoolExecutor(4) as ex: rs = list(ex.map(lambda c: subprocess.run(c, capture_output=True, cwd=cwd, env=envs), cmds))
    t = time.perf_counter() - t
    bad = [r for r in rs if r.returncode]
    if bad: print("BAD", len(bad), cmds[0], bad[0].stdout[-500:], bad[0].stderr[-300:])
    return t
def base(e, i, add=(), drop=(), z7=False):
    a = split(e["command"])[1:]; r = []
    for x in a:
        if x.startswith(("/Fo", "/Fd")) or x == "/FS" or x in drop: continue
        if x in ("/Zi", "-Zi", "/Z7", "-Z7"): continue
        r.append(x)
    r += ["/Z7"] if z7 else ["/Zi", f"/Fd{out}\\p{i%8}.pdb", "/FS"]
    return [cl, *r, "/showIncludes", *add, f"/Fo{out}\\{i}.obj"]
V = {"cmake": {}, "z7": dict(z7=True)}
for f in ("/utf-8", "/FC", "/diagnostics:caret", "/permissive-", "/Zc:__cplusplus", "/Zc:preprocessor", "/W3", "/external:W0", "/TP"):
    V[f] = dict(add=(f,))
V["all"] = dict(z7=True, add=("/utf-8", "/FC", "/diagnostics:caret", "/permissive-", "/Zc:__cplusplus", "/Zc:preprocessor", "/W3", "/TP"))
# CMake+'s own commands, without precompiled headers, in this process's environment.
man.write_text(text.replace("std_pch = true", "std_pch = false").replace("project_pch = true", "project_pch = false"), encoding="utf-8")
sh([exe, "-C", str(src), "graph"], env=env)
def ours():
    r = sh([str(Path(exe).with_name("ninja.exe")), "-C", str(src), "-f", "out/debug/build.ninja", "-t", "commands"]) if (src / "out/debug/build.ninja").exists() else None
    ls = [l for l in (r.stdout.splitlines() if r else []) if "/showIncludes" in l]
    return ls
mine = ours(); print("CMake+:", mine[:1])
names = {e["file"].replace("\\", "/").lower() for e in db}
sel = [l for l in mine if any(n in l.replace("\\", "/").lower() for n in names)]
for l in sel:
    for m in re.findall(r"/Fo\"?([^\s\"]+)", l): os.makedirs(os.path.dirname(os.path.join(src, m)), exist_ok=True)
print(len(sel), "of ours")
res = {}
for rnd in range(0):
    ks = list(V); random.shuffle(ks)
    for k in ks: res.setdefault(k, []).append(timed([base(e, i, **V[k]) for i, e in enumerate(db)]))
    if sel: res.setdefault("ours", []).append(timed([l for l in sel], cwd=src))
for k, v in sorted(res.items(), key=lambda x: min(x[1])): print(f"{k:22} min {min(v):6.2f}  {[round(x,2) for x in v]}", flush=True)

# One tiny file, one at a time: what a start costs.
tiny = work / "t.cpp"; tiny.write_text("int f(){return 1;}\n")
for k, add in {} and {"plain": [], "z7": ["/Z7"], "zi": ["/Zi", f"/Fd{out}\\t.pdb"], "z7+permissive-": ["/Z7", "/permissive-"], "z7+zcpre": ["/Z7", "/Zc:preprocessor"],
               "z7+utf8": ["/Z7", "/utf-8"], "z7+caret": ["/Z7", "/diagnostics:caret"], "z7+FC": ["/Z7", "/FC"], "z7+std17": ["/Z7", "/std:c++17"]}.items():
    ts = []
    for _ in range(12):
        t = time.perf_counter(); subprocess.run([cl, "/nologo", "/c", *add, str(tiny), f"/Fo{out}\\t.obj"], capture_output=True); ts.append(time.perf_counter() - t)
    print(f"tiny {k:18} {min(ts)*1000:6.1f} ms  median {sorted(ts)[6]*1000:6.1f}")

# Idea 27, with precompiled headers as usual.
man.write_text(text, encoding="utf-8")
sh([exe, "-C", str(src), "build"], env=env)
lines = [l for l in ours() if "/Yu" in l]
print("PCH command:", lines[:1])
groups = {}
for l in lines:
    m = re.search(r'\s/c\s+("[^"]+"|\S+)', l)
    f = m.group(1).strip('"'); rest = re.sub(r'\s/c\s.*', '', l.split(' -- ', 1)[-1])
    rest = re.sub(r'"?/Fo\S*', '', rest)
    groups.setdefault(rest, []).append(f)
print("groups:", sorted((len(v) for v in groups.values()), reverse=True)[:40], "files", len(lines))
def batches(n, mp=False):
    cmds = []
    for gi, (rest, fs) in enumerate(groups.items()):
        for i in range(0, len(fs), n):
            d = out / f"b{gi}_{i}"; d.mkdir(exist_ok=True)
            rsp = d / "a.rsp"; rsp.write_text(" ".join(f'"{f}"' for f in fs[i:i+n]))
            cmds.append(f'{rest} /c @"{rsp}" /Fo"{d}\\\\"')
    return cmds
res = {}
for rnd in range(3):
    for n in (1, 2, 4, 8, 16): res.setdefault(n, []).append(timed(batches(n), cwd=src))
for n, v in res.items(): print("files per cl", n, "min", round(min(v), 2), [round(x, 2) for x in v])
