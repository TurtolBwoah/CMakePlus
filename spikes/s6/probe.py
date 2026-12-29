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


def heads(d):
    big = d[:4] == b"\0\0\xff\xff"
    n = struct.unpack_from("<I", d, 44)[0] if big else struct.unpack_from("<H", d, 2)[0]
    off = 56 if big else 20
    return [off + 40 * i for i in range(n)]
def sec(d, h):
    size, ptr = struct.unpack_from("<II", d, h + 16)
    return d[h:h + 8].rstrip(b"\0").decode("latin1"), ptr, size
def subs(b):
    at = 4; out = []
    while at + 8 <= len(b):
        k, n = struct.unpack_from("<II", b, at); out.append((k, at + 8, n)); at = (at + 8 + n + 3) & ~3
    return out
def kinds(d):
    return [[hex(k) for k, _, _ in subs(d[p:p + n])] for h in heads(d) for name, p, n in [sec(d, h)] if name == ".debug$S"][:2]

def resign(path, value=None):
    """The signature that ties objects to a precompiled header's object: set to `value` (default: a hash of its types)."""
    d = bytearray(rd(path)); did = []
    for h in heads(d):
        name, p, n = sec(d, h)
        if name in (".debug$P", ".debug$T") and n > 8:
            at = p + 4
            while at + 4 <= p + n:
                ln, leaf = struct.unpack_from("<HH", d, at)
                if leaf == 0x1509: did.append(("PRECOMP", *struct.unpack_from("<III", d, at + 4))); sig = at + 12; break
                if leaf == 0x0014: did.append(("ENDPRECOMP", *struct.unpack_from("<I", d, at + 4))); sig = at + 4; break
                at += 2 + ln
            else: continue
            if value is None:
                value = zlib.crc32(b"key")
            struct.pack_into("<I", d, sig, value)
    for h in heads(d):
        name, p, n = sec(d, h)
        if name != ".debug$S": continue
        for k, at, ln in subs(bytes(d[p:p + n])):
            if k == 0xF1 and ln > 8 and struct.unpack_from("<H", d, p + at + 2)[0] == 0x1101:
                did.append(("OBJNAME", hex(struct.unpack_from("<I", d, p + at + 4)[0])))
                if struct.unpack_from("<I", d, p + at + 4)[0]: struct.pack_into("<I", d, p + at + 4, value)
    open(path, "wb").write(d); return value, did

def rename(path, new):
    """The object name in LF_PRECOMP."""
    d = bytearray(rd(path))
    for h in heads(d):
        name, p, n = sec(d, h)
        if name != ".debug$T": continue
        ln, leaf = struct.unpack_from("<HH", d, p + 4)
        assert leaf == 0x1509, hex(leaf)
        rec = struct.pack("<H", leaf) + bytes(d[p + 8:p + 20]) + new.encode() + b"\0"
        while (len(rec) + 2) % 4: rec += bytes([0xF0 | (4 - (len(rec) + 2) % 4)])
        nb = bytes(d[p:p + 4]) + struct.pack("<H", len(rec)) + rec + bytes(d[p + 6 + ln:p + n])
        d += b"\0" * (-len(d) % 4); struct.pack_into("<II", d, h + 16, len(nb), len(d)); d += nb
    open(path, "wb").write(d)

def expand(path, root):
    """Relative file names in the debug information become absolute ones."""
    d = bytearray(rd(path)); done = 0
    for h in heads(d):
        name, p, n = sec(d, h)
        if name != ".debug$S": continue
        b = bytes(d[p:p + n]); S = subs(b)
        st = [x for x in S if x[0] == 0xF3]; ck = [x for x in S if x[0] == 0xF4]
        if not st or not ck: continue
        assert st[-1] == S[-1] or True
        table = bytearray(b[st[0][1]:st[0][1] + st[0][2]]); nb = bytearray(b)
        at, end = ck[0][1], ck[0][1] + ck[0][2]
        while at < end:
            o, ln = struct.unpack_from("<IB", b, at)
            f = bytes(table[o:table.index(0, o)])
            if f[1:2] != b":" and not f.startswith(b"\\\\"):
                struct.pack_into("<I", nb, at, len(table)); table += root.replace("/", "\\").encode() + b"\\" + f + b"\0"; done += 1
            at = (at + 6 + ln + 3) & ~3
        # The old table becomes one to skip; the new one goes to the end, and the section to the end of the file.
        struct.pack_into("<I", nb, st[0][1] - 8, 0x800000F3)
        nb += b"\0" * (-len(nb) % 4) + struct.pack("<II", 0xF3, len(table)) + table
        nb += b"\0" * (-len(nb) % 4)
        d += b"\0" * (-len(d) % 4); struct.pack_into("<II", d, h + 16, len(nb), len(d)); d += nb
    open(path, "wb").write(d); return done

LINES = r"""
import ctypes, sys
from ctypes import wintypes as w
d = ctypes.WinDLL("dbghelp"); H = ctypes.c_void_p(77)
class SI(ctypes.Structure): _fields_=[("SizeOfStruct",w.ULONG),("TypeIndex",w.ULONG),("Reserved",ctypes.c_ulonglong*2),("Index",w.ULONG),("Size",w.ULONG),("ModBase",ctypes.c_ulonglong),("Flags",w.ULONG),("Value",ctypes.c_ulonglong),("Address",ctypes.c_ulonglong),("Register",w.ULONG),("Scope",w.ULONG),("Tag",w.ULONG),("NameLen",w.ULONG),("MaxNameLen",w.ULONG),("Name",ctypes.c_char*512)]
class L(ctypes.Structure): _fields_=[("SizeOfStruct",w.DWORD),("Key",ctypes.c_void_p),("LineNumber",w.DWORD),("FileName",ctypes.c_char_p),("Address",ctypes.c_ulonglong)]
d.SymSetOptions(0x10); d.SymInitialize(H, None, False)
d.SymLoadModuleEx.restype=ctypes.c_ulonglong; d.SymLoadModuleEx.argtypes=[ctypes.c_void_p,ctypes.c_void_p,ctypes.c_char_p,ctypes.c_char_p,ctypes.c_ulonglong,w.DWORD,ctypes.c_void_p,w.DWORD]
print("      loaded", hex(d.SymLoadModuleEx(H,None,sys.argv[1].encode(),None,0x140000000,0,None,0)))
for n in ("here","main","Lib::get","libFile"):
    s=SI(); s.SizeOfStruct=88; s.MaxNameLen=500
    ok=d.SymFromName(H,n.encode(),ctypes.byref(s)); l=L(); l.SizeOfStruct=ctypes.sizeof(L); x=w.DWORD()
    r=d.SymGetLineFromAddr64(H,ctypes.c_ulonglong(s.Address),ctypes.byref(x),ctypes.byref(l)) if ok else 0
    print("     ", n, bool(ok), l.FileName.decode() if r else None, l.LineNumber, "type", s.TypeIndex)
"""
open("lines.py", "w").write(LINES)

setup()
print(subprocess.run([exe("cl.exe")], env=E, capture_output=True, text=True).stderr.splitlines()[0])
def pch(root, h, flags, *extra): return cc(root, flags, root + "/out/stub.cpp", f"out/{h}.obj", f"/Yc{h}.h", f"/Fpout/{h}.pch", f"/FI{h}.h", "/Yl-", "/I" + root + "/out", *extra)
def use(root, h, flags, src, obj, *extra): return cc(root, flags, root + "/" + src, obj, f"/Yu{h}.h", f"/Fpout/{h}.pch", f"/FI{h}.h", "/I" + root + "/out", *extra)
for r in (A, B): open(r + "/out/stub.cpp", "w").close()
T = lambda r: ["/d1trimfile:" + r.replace("/", "\\") + "\\"]

def link(objs, *extra):
    l = run(B, "link.exe", "/DEBUG:FULL", *extra, "/OUT:out/x.exe", *objs)
    print("     rc", l.returncode, "|", subprocess.run([B + "/out/x.exe"], capture_output=True, text=True).stdout.strip() if l.returncode == 0 else "")
    if l.returncode == 0:
        pdb = rd(B + "/out/x.pdb")
        print("     pdb size", len(pdb), "names", sorted(set(re.findall(rb"[\x20-\x7e]*(?:a\.cpp|lib\.h)", pdb)))[:6])
        q = subprocess.run([sys.executable, "lines.py", (B + "/out/x.exe").replace("/", "\\")], capture_output=True, text=True); print((q.stdout + q.stderr[-300:]).rstrip())
def cp(o, n): shutil.copyfile(f"{A}/out/{o}.obj", f"{B}/out/{n}.obj")
for fl, F in (("debug", DBG), ("release", REL)):
    h = "pch"; print("==", fl)
    for r in (A, B):
        pch(r, h, F, *T(r))
        for s in ("a", "main"): use(r, h, F, f"src/{s}.cpp", f"out/{s}.obj", *T(r))
    print("  control: B's own"); link(["out/a.obj", "out/main.obj", "out/pch.obj"])
    for r in (A, B):
        v, what = resign(r + "/out/pch.obj"); w2 = [resign(f"{r}/out/{s}.obj", v)[1] for s in ("a", "main")]
        print("  signatures", hex(v), what, w2)
    print("  B's own, signed"); link(["out/a.obj", "out/main.obj", "out/pch.obj"])
    cp("a", "aA"); cp("main", "mainA"); cp("pch", "pchA")
    print("  A's all three"); link(["out/aA.obj", "out/mainA.obj", "out/pchA.obj"])
    print("  A's objects, B's pch.obj"); link(["out/aA.obj", "out/mainA.obj", "out/pch.obj"])
    for o in ("aA", "mainA"): rename(f"{B}/out/{o}.obj", (B + "/out/pch.obj").replace("/", "\\"))
    print("  and its name"); link(["out/aA.obj", "out/mainA.obj", "out/pch.obj"])
    print("  and absolute names:", [expand(f"{B}/out/{o}.obj", B) for o in ("aA", "mainA", "pch")]); link(["out/aA.obj", "out/mainA.obj", "out/pch.obj"])
    print("  incremental, twice, the second after a changed object")
    link(["out/aA.obj", "out/mainA.obj", "out/pch.obj"], "/INCREMENTAL")
    t = open(B + "/src/a.cpp").read(); open(B + "/src/a.cpp", "w").write(t.replace("x + 1", "x + 5")); use(B, h, F, "src/a.cpp", "out/aA.obj", *T(B)); open(B + "/src/a.cpp", "w").write(t)
    resign(B + "/out/aA.obj", v); expand(B + "/out/aA.obj", B); link(["out/aA.obj", "out/mainA.obj", "out/pch.obj"], "/INCREMENTAL")
