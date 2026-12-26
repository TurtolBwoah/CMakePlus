import subprocess, os, sys, struct, glob
sys.path.insert(0, "tests/integration"); import features_test as f
os.makedirs("w", exist_ok=True); os.chdir("w")
src = {"a": "struct D { virtual ~D() {} int v = 1; }; D* make() { return new D[2]; } void drop(D* d) { delete[] d; }",
       "b": "struct D { virtual ~D() {} int v = 1; }; int b() { D d; return d.v; }",
       "w": "__attribute__((weak)) int weak_def() { return 1; } __attribute__((weak)) int weak_undef(); int c() { return weak_undef ? weak_def() : 0; } __asm__(\".weak wk\\n.set wk, other\"); extern \"C\" int other = 1;"}
for n, t in src.items(): open(n + ".cpp", "w").write(t)
vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
env = dict(l.split("=", 1) for l in out.splitlines() if "=" in l)
def sh(c): print(c); print(subprocess.run(c, env=env, shell=True, capture_output=True, text=True).stdout[-500:])
sh("cl /nologo /c /EHsc a.cpp b.cpp")
L = r'"C:\Program Files\LLVM\bin\%s"'
sh(L % "clang-cl.exe" + " /c w.cpp"); sh(L % "clang-cl.exe" + " /c /Fob_clang.obj b.cpp")
def weak(p):
    d = open(p, "rb").read(); at, n = struct.unpack_from("<II", d, 8); s = at + 18 * n; i = 0
    while i < n:
        o = at + 18 * i; name = d[o:o+8]
        if name[:4] == b"\0" * 4: k = s + struct.unpack_from("<I", d, o + 4)[0]; name = d[k:d.index(b"\0", k)]
        val, sec, typ, cls, aux = struct.unpack_from("<IhHBB", d, o + 8)
        if cls == 105: print("WEAK", p, name.rstrip(b"\0"), "characteristics", struct.unpack_from("<II", d, o + 18)[1], "section", sec, "value", val)
        i += 1 + aux
for p in sorted(glob.glob("*.obj")):
    weak(p)
    for tool in ("lib", L % "llvm-lib.exe"):
        sh(f"{tool} /nologo /OUT:x.lib {p}"); print("INDEX", p, tool, sorted(f.library(open("x.lib", "rb").read())[1]))
