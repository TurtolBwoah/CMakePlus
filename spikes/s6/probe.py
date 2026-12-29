"""Temporary: what ties cl's output to the folder it was made in."""
import ctypes, os, re, shutil, struct, subprocess, sys, zlib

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
open(A + "/out/stub.cpp", "w").close()
back = "/d1trimfile:" + A.replace("/", "\\") + "\\"; fwd = "/d1trimfile:" + A + "/"
def pch(sl, *x): return cc(A, DBG, "out/stub.cpp", "out/pch.obj", f"/Yc{A}/out/pch.h", "/Fpout/p.pch", f"/FI{A}/out/pch.h", "/Yl-", *x)
def use(src, *x): return cc(A, DBG, src, "out/" + src[4:-4] + ".obj", f"/Yu{A}/out/pch.h", "/Fpout/p.pch", f"/FI{A}/out/pch.h", *x)
def pch2(root, *x): return cc(root, DBG, "out/stub.cpp", "out/pch.obj", f"/Yc{root}/out/pch.h", "/Fpout/p.pch", f"/FI{root}/out/pch.h", *x)
def use2(root, *x): return cc(root, DBG, "src/a.cpp", "out/a.obj", f"/Yu{root}/out/pch.h", "/Fpout/p.pch", f"/FI{root}/out/pch.h", *x)
open(B + "/out/stub.cpp", "w").close()
for extra in ([], ["/Yl"], ["/Ylkestrel"], ["/Yl-"]):
    for r in (A, B):
        pch2(r, *extra); use2(r)
        for o in ("pch", "a"):
            d = rd(f"{r}/out/{o}.obj")
            print(extra, r, o, len(d), [d[max(0, m.start() - 24):m.end() + 6] for m in re.finditer(rb"[\x20-\x7e]*PchSym[\x20-\x7e]*", d)][:4])
            strtab = struct.unpack_from("<I", d, 8)[0] + 18 * struct.unpack_from("<I", d, 12)[0]
            for m in re.finditer(rb"[\x21-\x7e]*PchSym[\x20-\x7e]*", d):
                off = m.start() - strtab
                if off > 0:
                    for k in range(struct.unpack_from("<I", d, 12)[0]):
                        e = struct.unpack_from("<I", d, 8)[0] + 18 * k
                        if d[e:e + 8] == struct.pack("<II", 0, off): print("     symbol", k, struct.unpack_from("<IhHBB", d, e + 8))
