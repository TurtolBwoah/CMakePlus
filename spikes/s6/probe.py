"""Temporary: what ties cl's output to the folder it was made in."""
import os, re, shutil, struct, subprocess, sys

W = "D:/p6"
A, B = W + "/one", W + "/deeper/second-one"
FILES = {
    "inc/lib.h": '#pragma once\n#include <string>\nstruct Lib { std::string s; int n; int get() const; };\n'
                 'inline const char* libFile() { return __FILE__; }\ntemplate <class T> T twice(T t) { return t + t; }\n',
    "inc/guard.h": '#ifndef G_H\n#define G_H\n#include <vector>\nstruct Guard { std::vector<int> v; };\n#endif\n',
    "src/a.cpp": '#include "lib.h"\n#include "guard.h"\n#include <cassert>\n#include <cstdio>\nnamespace { int hidden(int x) { return x + 1; } struct Q { int q; }; }\n'
                 'int Lib::get() const { Q q{n}; assert(n > 0); return hidden(q.q); }\nconst char* here() { return __FILE__; }\n',
    "src/main.cpp": '#include "lib.h"\n#include "guard.h"\n#include <cstdio>\nconst char* here();\n'
                    'int main() { Lib l{"x", twice(2)}; Guard g; g.v.push_back(l.get()); std::printf("%d %s %s\\n", g.v[0], here(), libFile()); }\n',
}

def setup():
    shutil.rmtree(W, ignore_errors=True)
    for root in (A, B):
        for p, t in FILES.items():
            os.makedirs(os.path.dirname(f"{root}/{p}"), exist_ok=True)
            open(f"{root}/{p}", "w", newline="\n").write(t)
        os.makedirs(f"{root}/out", exist_ok=True)
        open(f"{root}/out/pch.h", "w", newline="\n").write(f'#include "{root}/inc/lib.h"\n#include "{root}/inc/guard.h"\n')
        open(f"{root}/out/std.h", "w", newline="\n").write("#include <string>\n#include <vector>\n#include <cstdio>\n")

def env():
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe", "-latest", "-property", "installationPath"],
                        capture_output=True, text=True).stdout.strip()
    out = subprocess.run(f'call "{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', shell=True, capture_output=True, text=True).stdout
    e = dict(l.split("=", 1) for l in out.splitlines() if "=" in l)
    e["PATH"] = e.get("PATH") or e.get("Path")
    return e

E = env()
def exe(n): return shutil.which(n, path=E["PATH"])
def run(root, tool, *a, quiet=False):
    p = subprocess.run([exe(tool), "/nologo", *a], cwd=root, env=E, capture_output=True, text=True, errors="replace")
    if (p.returncode or "warning" in p.stdout or "error" in p.stdout) and not quiet:
        print(f"   [{tool} rc={p.returncode}]", *[l[:230] for l in p.stdout.splitlines() if "warning" in l or "error" in l][:5], sep="\n     ")
    return p
def rd(p): return open(p, "rb").read()

DBG = ["/std:c++20", "/EHsc", "/permissive-", "/Zc:preprocessor", "/utf-8", "/W3", "/Od", "/RTC1", "/Z7", "/MDd"]
REL = ["/std:c++20", "/EHsc", "/permissive-", "/Zc:preprocessor", "/utf-8", "/W3", "/O2", "/Gy", "/Gw", "/Z7", "/MD", "/DNDEBUG"]

def sections(d):
    n, = struct.unpack_from("<H", d, 2); off = 20 + struct.unpack_from("<H", d, 16)[0]
    if d[:4] == b"\0\0\xff\xff": n, = struct.unpack_from("<I", d, 44); off = 56
    for i in range(n):
        h = d[off + 40 * i: off + 40 * i + 40]
        size, ptr = struct.unpack_from("<II", h, 16)
        yield h[:8].rstrip(b"\0").decode("latin1"), d[ptr:ptr + size] if ptr else b""
def where(d, root):
    n = root[3:].lower().replace("/", "\\").encode(); c = {}
    for name, s in sections(d):
        k = s.lower().replace(b"/", b"\\").count(n)
        if k: c[name] = c.get(name, 0) + k
    return c, d.lower().replace(b"/", b"\\").count(n)
def compare(x, y):
    a, b = dict(), dict()
    diff = {}
    for (n1, s1), (n2, s2) in zip(sections(x), sections(y)):
        if n1 != n2: diff["ORDER"] = 1
        if s1 != s2: diff[n1] = diff.get(n1, 0) + 1
    return "SAME" if x == y else f"size {len(x)}/{len(y)} differing sections {diff}"
def cc(root, flags, src, obj, *extra, quiet=False):
    return run(root, "cl.exe", *flags, "/I" + root + "/inc", *extra, "/c", src, "/Fo" + obj, quiet=quiet)

setup()
print(subprocess.run([exe("cl.exe")], env=E, capture_output=True, text=True).stderr.splitlines()[0])
maps = lambda r: {
    "plain": [], "Brepro": ["/Brepro"],
    "trimfile": ["/Brepro", "/d1trimfile:" + r.replace("/", "\\") + "\\"],
    "trimfile/": ["/Brepro", "/d1trimfile:" + r + "/"],
    "pathmap": ["/Brepro", f"/pathmap:{r}=."],
    "pathmap\\": ["/Brepro", "/pathmap:" + r.replace("/", "\\") + "=."],
    "determ+pathmap": ["/experimental:deterministic", f"/pathmap:{r}=."],
    "pathmap+trim": ["/Brepro", f"/pathmap:{r}=.", "/d1trimfile:" + r.replace("/", "\\") + "\\"],
}
for fl, F in (("debug", DBG), ("release", REL)):
    for m in maps(A):
        objs = []
        for r in (A, B):
            cc(r, F + maps(r)[m], r + "/src/a.cpp", "out/a.obj"); objs.append(rd(r + "/out/a.obj"))
        print(f"{fl} {m}: {compare(*objs)}; root in A's: {where(objs[0], A)}")
        if m in ("pathmap", "pathmap+trim"):
            s = sorted(set(re.findall(rb"[\x20-\x7e]*a\.cpp[\x20-\x7e]*", objs[0])), key=len)
            print("    ", [x[:200] for x in s][:6])

print("== precompiled headers")
def pch(root, h, flags, *extra): return cc(root, flags, root + "/out/stub.cpp", f"out/{h}.obj", f"/Yc{h}.h", f"/Fpout/{h}.pch", f"/FI{h}.h", "/I" + root + "/out", *extra)
def use(root, h, flags, src, obj, *extra): return cc(root, flags, root + "/" + src, obj, f"/Yu{h}.h", f"/Fpout/{h}.pch", f"/FI{h}.h", "/I" + root + "/out", *extra)
for r in (A, B): open(r + "/out/stub.cpp", "w").close()
for fl, F in (("debug", DBG), ("debug Brepro", DBG + ["/Brepro"]), ("release Brepro", REL + ["/Brepro"])):
  for m in ("plain", "pathmap"):
    X = lambda r: [f"/pathmap:{r}=."] if m == "pathmap" else []
    for h in ("std", "pch"):
        setupd = [pch(r, h, F, *X(r)).returncode for r in (A, B)]
        pa, pb, oa, ob = rd(f"{A}/out/{h}.pch"), rd(f"{B}/out/{h}.pch"), rd(f"{A}/out/{h}.obj"), rd(f"{B}/out/{h}.obj")
        nd = sum(1 for x, y in zip(pa, pb) if x != y) if len(pa) == len(pb) else -1
        print(f"{fl} {m} {h}: rc {setupd} pch sizes {len(pa)} {len(pb)} differing bytes {nd}; A in pch {where.__wrapped__ if 0 else pa.lower().replace(b'/', bytes([92])).count(A[3:].lower().replace('/', chr(92)).encode())}; pch obj {compare(oa, ob)}")
        for r in (A, B):
            for s in ("a", "main"): use(r, h, F, f"src/{s}.cpp", f"out/{s}.obj", *X(r))
        aa, ab = rd(A + "/out/a.obj"), rd(B + "/out/a.obj")
        print("   a.obj:", compare(aa, ab), "root:", where(aa, A))
        # A's objects linked with B's precompiled header object
        l = run(B, "link.exe", "/DEBUG:FULL", "/OUT:out/x.exe", A + "/out/a.obj", "out/main.obj", f"out/{h}.obj")
        print("   A's object, B's pch.obj: link rc", l.returncode, "|", subprocess.run([B + "/out/x.exe"], capture_output=True, text=True).stdout.strip() if l.returncode == 0 else "")
        # A's precompiled header used in B
        shutil.copyfile(f"{A}/out/{h}.pch", f"{B}/out/{h}.pch"); shutil.copyfile(f"{A}/out/{h}.obj", f"{B}/out/{h}.obj")
        for hide in (False, True):
            if hide: os.rename(A, A + "-gone")
            rc = [use(B, h, F, f"src/{s}.cpp", f"out/{s}.obj", *X(B)).returncode for s in ("a", "main")]
            print(f"   A's pch used in B (A {'gone' if hide else 'there'}): rc {rc}", end="")
            if not any(rc):
                n = rd(B + "/out/a.obj")
                l = run(B, "link.exe", "/DEBUG:FULL", "/OUT:out/x.exe", "out/a.obj", "out/main.obj", f"out/{h}.obj")
                print("; same as with B's own:", compare(ab, n), "; A in it:", where(n, A), "; link rc", l.returncode, end="")
            print()
            if hide: os.rename(A + "-gone", A)
