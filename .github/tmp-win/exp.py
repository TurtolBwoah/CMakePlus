# experiments on what the self build left behind
root = os.path.join(work, "self"); E = vcenv()
def commands(cfg):
    n = os.path.join(os.path.dirname(exe), "ninja.exe")
    return subprocess.run([n, "-f", f"out/{cfg}/build.ninja", "-t", "commands"], cwd=root, capture_output=True, text=True).stdout.splitlines()
def best(cmd, n=5, cwd=root):
    ts = [];
    for _ in range(n):
        dt, p = sh(cmd, cwd=cwd, env=E, ok=False); ts.append(dt)
    return f"min {min(ts)*1000:.0f} ms med {sorted(ts)[n//2]*1000:.0f} ms rc {p.returncode} {(p.stdout+p.stderr)[-300:].strip()!r}"
def pick(cfg, what): return next((c for c in commands(cfg) if what in c), None)
print("---- wrapper cost")
c = pick("debug", "quote.cpp"); print(c)
if c:
    bare = c.split(" -- ", 1)[1] if " -- " in c else c
    for _ in range(2): print("wrapped", best(c)); print("bare", best(bare))
    print("noop wrapper", best(f'"{exe}" --version', 10)); print("cmd exit", best("exit 0", 10))
print("---- archives")
libc = r"C:\Program Files\LLVM\bin\llvm-lib.exe"
for cfg in ("debug", "release"):
    c = pick(cfg, "llvm-lib") or next(c for c in commands(cfg) if "lib.exe" in c)
    print(c); print(best(c))
    rsp = c.split("@")[-1].strip('"')
    print("llvm-lib", best(f'"{libc}" /nologo @{rsp}')); print("llvm-lib thin", best(f'"{libc}" /nologo /llvmlibthin @{rsp}'))
    print("lib.exe", best(f'lib.exe /nologo @{rsp}'))
print("---- links")
for cfg in ("debug", "release"):
    for t in ("bin/cmakeplus.exe", "bin/test_model.exe"):
        c = next((c for c in commands(cfg) if "@" in c and "link" in c.lower() and False), None)
        # find the rsp whose text names the output
        for f in os.listdir(os.path.join(root, "out", cfg, "rsp")):
            p = os.path.join(root, "out", cfg, "rsp", f); txt = open(p, "rb").read().decode("utf-16")
            if t in txt and "/OUT:" in txt: break
        else: continue
        new = os.path.join(root, "x.rsp"); 
        def variant(name, linker, edit=lambda s: s, n=5):
            s = edit(re.sub(r"/OUT:\S+", "/OUT:x.exe", re.sub(r"/PDB:\S+", "/PDB:x.pdb", txt)))
            open(new, "wb").write(s.encode("utf-16")); ts = []
            for _ in range(n):
                for q in ("x.exe", "x.pdb", "x.ilk"):
                    try: os.remove(os.path.join(root, q))
                    except OSError: pass
                dt, p = sh(f'"{linker}" /nologo @x.rsp', cwd=root, env=E, ok=False); ts.append(dt)
            print(cfg, t, name, f"min {min(ts):.2f} med {sorted(ts)[n//2]:.2f} rc {p.returncode}", (p.stdout+p.stderr)[-300:].strip(), flush=True)
        L = "link.exe"; LL = r"C:\Program Files\LLVM\bin\lld-link.exe"
        variant("link", L)
        variant("link no incremental", L, lambda s: s.replace("/INCREMENTAL\r", "/INCREMENTAL:NO\r"))
        variant("link fastlink", L, lambda s: s.replace("/DEBUG:FULL", "/DEBUG:FASTLINK"))
        variant("link noicf", L, lambda s: s.replace("/OPT:ICF", "/OPT:NOICF"))
        variant("link nobrepro", L, lambda s: s.replace("/Brepro\r\n", ""))
        variant("lld", LL, lambda s: s)
        variant("lld noicf", LL, lambda s: s.replace("/OPT:ICF", "/OPT:NOICF"))
        variant("lld ghash", LL, lambda s: s.replace("/DEBUG:FULL", "/DEBUG:GHASH"))
print("---- PCH sharing")
d = os.path.join(work, "pch"); os.makedirs(d, exist_ok=True)
open(d + "/h.hxx", "w").write("".join(f"#include <{h}>\n" for h in "algorithm string vector map set format filesystem functional optional expected chrono thread mutex".split()))
open(d + "/h.cxx", "w").write("// pch\n"); open(d + "/u.cpp", "w").write("#include <string>\n#include <vector>\n#include <map>\nint f() { std::map<std::string, std::vector<int>> m; m[\"a\"].push_back(FOO); return (int)m.size(); }\nint main() { return f(); }\n")
os.makedirs(d + "/inc", exist_ok=True)
cc = [("cl", "/Zc:preprocessor")] if tc == "msvc" else [("cl", "/Zc:preprocessor"), (r'"C:\Program Files\LLVM\bin\clang-cl.exe"', "")]
for cl, x in cc:
  for o in ("/Od /RTC1 /MDd", "/O2 /Ob2 /Gy /Gw /MD /DNDEBUG"):
    base = f"{cl} /nologo /TP /std:c++latest /EHsc /permissive- /Zc:__cplusplus {x} /utf-8 /W4 {o} /Z7 /c"
    print(cl, o); print(" create", best(f"{base} h.cxx /Ych.hxx /Fpp.pch /FIh.hxx /Fop.obj", 3, d))
    for n, flags in (("same", ""), ("define", "/DFOO=1"), ("define+inc", '/DFOO=1 /Iinc /DCMAKEPLUS_VERSION=\\"0.0.1\\"'), ("w3", "/DFOO=1 /W3"), ("w0", "/DFOO=1 /W0"), ("wx", "/DFOO=1 /WX"), ("we", "/DFOO=1 /we4834"), ("arch", "/DFOO=1 /arch:AVX2"), ("bigobj", "/DFOO=1 /bigobj"), ("Zc:inline", "/DFOO=1 /Zc:inline")):
        s = open(d + "/u.cpp").read()
        print("  use", n, best(f"{base} {flags or '/DFOO=1'} u.cpp /Yuh.hxx /Fpp.pch /FIh.hxx /Fou.obj", 3, d))
    print("  none", best(f"{base} /DFOO=1 u.cpp /Fou0.obj", 3, d))
    print("  link", best("link /nologo /DEBUG /OUT:u.exe u.obj p.obj", 1, d))
    for f in ("p.pch", "p.obj", "u.obj", "u0.obj"): print("  size", f, os.path.getsize(os.path.join(d, f)))
