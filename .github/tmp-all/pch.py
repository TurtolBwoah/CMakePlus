import subprocess, os, hashlib, re, time, sys
os.makedirs("D:/q", exist_ok=True); os.chdir("D:/q")
def w(f, t): open(f, "w", newline="\n").write(t)
def sh(*a):
    p = subprocess.run(a, capture_output=True, text=True, errors="replace"); print("RUN", " ".join(a)[:150], p.returncode, (p.stdout + p.stderr)[-300:].replace("\n", " | ") if p.returncode else ""); return p.returncode
def sha(f): return hashlib.sha256(open(f, "rb").read()).digest()
def count(f, x): return open(f, "rb").read().count(x) if os.path.exists(f) else None
H = "#pragma once\n#include <vector>\n#include <string>\n" + "".join(f"struct S{i} {{ int a[{i+1}]; std::vector<int> v; std::string f() const; }}; inline std::string S{i}::f() const {{ return std::to_string(v.size()); }}\n" for i in range(400))
for name, cl, extra in (("cl", "cl", []), ("clang-cl", "clang-cl", ["-Xclang", "-gsrc-hash=sha256", "-Xclang", "-fno-pch-timestamp"] )):
    w("h.h", H); w("h2.h", "#pragma once\nstruct T2 { int x; };\n"); w("pch.h", '#include "D:/q/h.h"\n#include "D:/q/h2.h"\n'); w("pch.cpp", ""); 
    for u in "ab": w(u + ".cpp", '#include "D:/q/h.h"\n#include "D:/q/h2.h"\nS7 g%s; T2 t%s; int f%s() { return (int)g%s.f().size(); }\n%s' % (u, u, u, u, "int fb(); int main() { return fa() + fb(); }\n" if u == "a" else ""))
    base = [cl, "/nologo", "/c", "/Z7", "/MDd", "/EHsc", "/std:c++20", "/utf-8"] + extra
    create = base + ["/Yc" + "D:/q/pch.h", "/FID:/q/pch.h", "/Fppch.pch", "/Fopch.obj", "pch.cpp"]
    use = lambda u, o: base + ["/Yu" + "D:/q/pch.h", "/FID:/q/pch.h", "/Fppch.pch", "/Fo" + o, u + ".cpp"]
    if sh(*create): continue
    sh(*use("a", "a.obj")); sh(*use("b", "b.obj"))
    old = sha("h.h")
    print(name, "old checksum in pch, pch.obj, a.obj:", count("pch.pch", old), count("pch.obj", old), count("a.obj", old), "size", os.path.getsize("pch.pch"), "hex", count("pch.pch", old.hex().encode()), "hash of pch.h", count("pch.pch", sha("pch.h")), "h2", count("pch.pch", sha("h2.h")))
    d = open("pch.pch", "rb").read(); at = [m.start() for m in re.finditer(re.escape(old), d)]; print("at", at[:10], [d[max(0, a-16):a].hex() for a in at[:4]])
    # sha256 in pieces?
    for n in (4, 8, 16): print("first", n, "bytes:", d.count(old[:n]), "last", n, d.count(old[-n:]))
    time.sleep(1.2); w("h.h", H + "// a comment\n"); new = sha("h.h")
    for f in ("pch.pch", "pch.obj", "a.obj"):
        x = open(f, "rb").read(); st = os.stat(f); open(f, "wb").write(x.replace(old, new)); os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns))
    print(name, "patched; new in pch", count("pch.pch", new))
    if not sh(*use("b", "b2.obj")):
        print(name, "b2.obj: new", count("b2.obj", new), "old", count("b2.obj", old))
        sh("link", "/nologo", "/debug", "/out:t.exe", "a.obj", "b2.obj", "pch.obj"); sh("D:/q/t.exe")
        print("pdb: new", count("t.pdb", new), "old", count("t.pdb", old))
