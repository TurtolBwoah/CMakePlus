# Temporary: which time stamp does an incremental link.exe go by, and can
# objects restored from the own cache within one second fool it?
import glob, os, re, shutil, subprocess, sys, time

exe = os.path.abspath(sys.argv[1])
vc = glob.glob(r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat")[0]
env = dict(l.split("=", 1) for l in subprocess.run(f'"{vc}" >nul && set', shell=True, capture_output=True, text=True).stdout.splitlines() if "=" in l)
W = os.path.abspath("lnkwork"); shutil.rmtree(W, ignore_errors=True); os.makedirs(W)
def sh(c, ok=True):
    p = subprocess.run(c, cwd=W, env=env, shell=True, capture_output=True, text=True)
    if ok and p.returncode: print("FAILED", c, p.stdout, p.stderr)
    return p.stdout
open(W + "/m.cpp", "w").write("int f(); int main() { return f(); }\n")
sh("cl /nologo /c /Z7 /Od m.cpp")
for v in (1, 2):
    open(W + "/f.cpp", "w").write(f"int f() {{ return {v}; }}\n")
    sh(f"cl /nologo /c /Z7 /Od f.cpp /Fof{v}.obj"); time.sleep(1.2)
def stamp(path, coff=None, mtime=None):
    b = bytearray(open(path, "rb").read())
    if coff is not None: b[4:8] = coff.to_bytes(4, "little")
    open(path, "wb").write(b)
    if mtime is not None: os.utime(path, (mtime, mtime))
now = int(time.time()) - 100
for lib in (True, False):
    for name, c2, m2 in (("same coff, same second", now, now + .4), ("same coff, new mtime", now, now + 5), ("new coff, same second", now + 5, now + .4), ("new coff, new mtime", now + 5, now + 5), ("new coff, same exact mtime", now + 5, now)):
        for f in glob.glob(W + "/app.*") + glob.glob(W + "/x.*"): os.remove(f)
        for v, c, m in ((1, now, now), (2, c2, m2)):
            shutil.copy(W + f"/f{v}.obj", W + "/x.obj"); stamp(W + "/x.obj", c, m)
            if lib: sh("del x.lib 2>nul & lib /nologo /OUT:x.lib x.obj")
            sh(f"link /nologo /DEBUG:FULL /INCREMENTAL /OPT:NOREF /OPT:NOICF /OUT:app.exe m.obj {'x.lib' if lib else 'x.obj'}")
        print("lib" if lib else "obj", "|", name, "| exit", subprocess.run([W + "/app.exe"]).returncode, "(2 is right)", flush=True)

# cmakeplus: go back and forth between two cached versions as fast as possible.
cenv = dict(os.environ, CMAKEPLUS_TOOLCHAIN="msvc", CMAKEPLUS_CACHE_DIR=W + "/store", CMAKEPLUS_CACHE_VERIFY="0")
for kind in ("lib", "obj"):
    root = W + "/p" + kind; os.makedirs(root + "/src"); os.makedirs(root + "/app")
    core = '[target.core]\ntype = "static"\nsources = ["src/*.cpp"]\n' if kind == "lib" else ""
    open(root + "/cmakeplus.toml", "w").write('format = 1\n[project]\nname = "p"\n[cache]\nbackend = "cmakeplus"\n' + core +
        f'[target.app]\ntype = "executable"\nsources = ["app/*.cpp"{"" if core else ", " + chr(34) + "src/*.cpp" + chr(34)}]\n' + ('deps = ["core"]\n' if core else ""))
    open(root + "/app/m.cpp", "w").write("#include <cstdio>\nint f(); int main() { std::printf(\"%d\", f()); }\n")
    bad = 0; times = []
    for i in range(60):
        v = i % 2 if i > 3 else i % 2
        open(root + "/src/f.cpp", "w").write(f"int f() {{ return {v}; }}\n")
        if i < 4: time.sleep(1.2)
        t = time.time()
        p = subprocess.run([exe, "build"], cwd=root, env=cenv, capture_output=True, text=True)
        times.append(time.time() - t)
        if p.returncode: print(p.stdout[-600:], p.stderr[-300:]); bad += 1; continue
        got = subprocess.run([root + "/out/debug/bin/app.exe"], capture_output=True, text=True).stdout
        if got != str(v): bad += 1; print("STALE", kind, i, "got", got, "want", v)
    print("cmakeplus", kind, "wrong:", bad, "of 60; median build", sorted(times)[30], p.stdout[-200:], flush=True)
