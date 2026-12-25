"""Temporary: can cl.exe and clang-cl precompiled headers be reused from a cache?"""
import hashlib, os, shutil, subprocess, sys, time
W = r"D:\pchx"
phase = sys.argv[1]
vs = subprocess.check_output([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe", "-latest", "-property", "installationPath"], text=True).strip()
env = {}
for l in subprocess.check_output(f'cmd /s /c ""{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set"', text=True).splitlines():
    if "=" in l:
        k, v = l.split("=", 1); env[k] = v
os.makedirs(W, exist_ok=True)
def w(p, s):
    p = os.path.join(W, p); os.makedirs(os.path.dirname(p), exist_ok=True); open(p, "w", newline="\n").write(s)
def run(*a, cwd=W):
    exe = shutil.which(a[0], path=env.get("Path") or env.get("PATH")) or a[0]
    p = subprocess.run([exe, *a[1:]], cwd=cwd, env=env, capture_output=True, text=True, errors="replace")
    return p.returncode, "\n".join(l for l in (p.stdout + p.stderr).splitlines() if "including file" not in l)
def h(p):
    return hashlib.sha256(open(os.path.join(W, p), "rb").read()).hexdigest()[:10]
def diffs(a, b):
    a, b = open(a, "rb").read(), open(b, "rb").read()
    at = [i for i in range(min(len(a), len(b))) if a[i] != b[i]]
    return f"sizes {len(a)} {len(b)}, {len(at)} bytes differ, first {at[:6]}"
SRC = {
 "inc/once.h": "#pragma once\nstruct Once { int v = 1; };\ninline int once() { return Once{}.v; }\n",
 "pch/h.hxx": '#include <vector>\n#include <string>\n#include <map>\n#include <format>\n#include "../inc/once.h"\n',
 "pch/h.cxx": "// stub\n",
 "a.cpp": '#include "inc/once.h"\n#include <string>\nint a() { std::map<int, std::string> m{{1, std::format("{}", once())}}; return (int)m[1].size(); }\n',
 "main.cpp": '#include "inc/once.h"\n#include <vector>\nint a();\nint main() { std::vector<int> v{a()}; return v[0] - once(); }\n',
}
CONF = {
 "debug": ["/Od", "/RTC1", "/Z7", "/MDd"], "release": ["/O2", "/Ob2", "/Gy", "/Gw", "/Z7", "/MD", "/DNDEBUG"],
 "debug-nobrepro": ["/Od", "/RTC1", "/Z7", "/MDd"],
 "release-nobrepro": ["/O2", "/Ob2", "/Gy", "/Gw", "/Z7", "/MD", "/DNDEBUG"],
 "ltcg": ["/O2", "/Z7", "/MD", "/DNDEBUG", "/GL"],
}
def flags(cl, conf):
    f = ["/nologo", "/showIncludes", "/FC", "/TP", "/std:c++20", "/EHsc", "/permissive-", "/Zc:__cplusplus", *CONF[conf], "/Brepro"]
    if "nobrepro" in conf: f.remove("/Brepro")
    if cl == "clang-cl": f = [x for x in f if x not in ("/RTC1", "/GL")]
    return f
def create(cl, conf, d):
    x = ["-Xclang", "-fno-pch-timestamp"] if cl == "clang-cl" else []
    t = time.time()
    r = run(cl, *flags(cl, conf), *x, "/YcD:/pchx/pch/h.hxx", f"/Fp{d}/h.pch", "/FID:/pchx/pch/h.hxx", "/c", "pch/h.cxx", f"/Fo{d}/h.obj")
    return r, time.time() - t
def use(cl, conf, d, s, o):
    t = time.time()
    r = run(cl, *flags(cl, conf), "/YuD:/pchx/pch/h.hxx", f"/Fp{d}/h.pch", "/FID:/pchx/pch/h.hxx", "/c", s, f"/Fo{d}/{s[0]}.obj")
    dt = time.time() - t
    if r[0] == 0: shutil.move(f"{W}/{d}/{s[0]}.obj", f"{W}/{o}")
    return r, dt
def link(objs, exe, extra=()):
    r = run("link", "/nologo", "/DEBUG", "/Brepro", *extra, "/OUT:" + exe, "/PDB:" + exe + ".pdb", *objs)
    if r[0] == 0: r = (r[0], r[1] + f" ran={run(os.path.join(W, exe))[0]}")
    return r
def rewrite():
    for k, v in SRC.items(): w(k, v)
def fresh(d):
    shutil.rmtree(os.path.join(W, d), ignore_errors=True); os.makedirs(os.path.join(W, d))
if phase == "make":
    rewrite()
    for cl in ("cl", "clang-cl"):
        for conf in CONF:
            if cl == "clang-cl" and conf == "ltcg": continue
            tag = f"{cl}/{conf}"
            p, k = f"p-{cl}-{conf}", f"keep-{cl}-{conf}"
            fresh(p); fresh(k)
            r, t = create(cl, conf, p); print(tag, "create", r, f"{t:.2f}s", {f: os.path.getsize(f"{W}/{p}/{f}") for f in os.listdir(f"{W}/{p}")})
            r, t = use(cl, conf, p, "a.cpp", f"{k}/a.obj"); print(tag, "use a", r, f"{t:.2f}s")
            use(cl, conf, p, "main.cpp", f"{k}/main.obj")
            for f in ("h.pch", "h.obj"): shutil.copy(f"{W}/{p}/{f}", f"{W}/{k}/{f}")
            print(tag, "link same", link([f"{k}/a.obj", f"{k}/main.obj", f"{p}/h.obj"], f"{k}/x.exe"))
            use(cl, conf, p, "a.cpp", f"{k}/a2.obj"); print(tag, "same pch, object again equal:", h(f"{k}/a.obj") == h(f"{k}/a2.obj"))
            # Built again from the same sources, one second or more later.
            time.sleep(1.2); fresh(p); create(cl, conf, p)
            for f in ("h.pch", "h.obj"): print(tag, "rebuilt", f, h(f"{p}/{f}") == h(f"{k}/{f}"), diffs(f"{W}/{p}/{f}", f"{W}/{k}/{f}"))
            print(tag, "MIXED link old objects + new pch object", link([f"{k}/a.obj", f"{k}/main.obj", f"{p}/h.obj"], f"{k}/y.exe"))
            use(cl, conf, p, "a.cpp", f"{k}/a3.obj"); print(tag, "object from rebuilt pch equal:", h(f"{k}/a.obj") == h(f"{k}/a3.obj"), diffs(f"{W}/{k}/a.obj", f"{W}/{k}/a3.obj"))
            # Restored: old bytes, new files, every header written again.
            fresh(p); time.sleep(1.2); rewrite()
            for f in ("h.pch", "h.obj"): open(f"{W}/{p}/{f}", "wb").write(open(f"{W}/{k}/{f}", "rb").read())
            r, _ = use(cl, conf, p, "a.cpp", f"{k}/a4.obj"); print(tag, "restored, headers rewritten:", r, "object equal:", h(f"{k}/a.obj") == h(f"{k}/a4.obj"))
            print(tag, "link restored", link([f"{k}/a.obj", f"{k}/main.obj", f"{p}/h.obj"], f"{k}/z.exe"), "exe equal:", h(f"{k}/x.exe") == h(f"{k}/z.exe"))
            sys.stdout.flush()
else:  # another machine, same path: files of the first one under D:\pchx
    print("machine", os.environ.get("COMPUTERNAME"))
    rewrite()
    for cl in ("cl", "clang-cl"):
        for conf in CONF:
            if cl == "clang-cl" and conf == "ltcg": continue
            tag = f"{cl}/{conf} other machine"
            p, k = f"p-{cl}-{conf}", f"keep-{cl}-{conf}"
            fresh(p)
            for f in ("h.pch", "h.obj"): shutil.copy(f"{W}/{k}/{f}", f"{W}/{p}/{f}")
            r, _ = use(cl, conf, p, "a.cpp", f"{k}/m.obj"); print(tag, "use", r, "object equal:", h(f"{k}/a.obj") == h(f"{k}/m.obj"))
            print(tag, "link", link([f"{k}/m.obj", f"{k}/main.obj", f"{p}/h.obj"], f"{k}/m.exe"))
            fresh(p); create(cl, conf, p); print(tag, "built here equals", h(f"{p}/h.pch") == h(f"{k}/h.pch"), diffs(f"{W}/{p}/h.pch", f"{W}/{k}/h.pch"))
            sys.stdout.flush()
