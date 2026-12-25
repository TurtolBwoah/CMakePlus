from concurrent.futures import ThreadPoolExecutor
root = os.path.join(work, "self"); E = vcenv(); msvc = tc == "msvc"
n = os.path.join(os.path.dirname(exe), "ninja.exe")
cmds = subprocess.run([n, "-f", f"out/{CFG}/build.ninja", "-t", "commands"], cwd=root, capture_output=True, text=True).stdout.splitlines()
cmds = [c.split(" -- ", 1)[-1] for c in cmds if " /c " in c]
names = ["src/manifest/manifest.cpp", "src/graph/builder.cpp", "src/model/model.cpp", "src/pkg/vcpkg.cpp", "src/profile/profile.cpp", "src/exec/prepass.cpp", "unit/pkg/pkg_test.cpp", "unit/model/model_test.cpp", "src/cache/store.cpp", "src/cli/build.cpp", "src/fp/hash.cpp", "src/diag/render.cpp"]
pick = [next(c for c in cmds if x in c) for x in names]
pch = next(c for c in cmds if "/Yc" in c)
print(pick[0]); print(pch)
def run(name, edit=lambda c: c, j=6, only=None):
    p = sh(edit(pch), cwd=root, env=E, ok=False)[1]
    if p.returncode: print(name, "PCH failed", (p.stdout + p.stderr)[-400:]); return
    todo = [edit(c) for c in (only or pick)]
    t = time.perf_counter()
    with ThreadPoolExecutor(j) as ex: rs = list(ex.map(lambda c: sh(c, cwd=root, env=E, ok=False), todo))
    bad = [r[1] for r in rs if r[1].returncode]
    size = sum(os.path.getsize(os.path.join(root, re.search(r'/Fo"?([^" ]+)', c)[1])) for c in todo if os.path.exists(os.path.join(root, re.search(r'/Fo"?([^" ]+)', c)[1])))
    print(f"EXP {CFG} {name}: wall {time.perf_counter()-t:.2f}s sum {sum(r[0] for r in rs):.1f}s obj {size/1e6:.1f}MB" + (f" FAILED {bad[0].stdout[-300:]}" if bad else ""), flush=True)
add = lambda f: (lambda c: c.replace(" /c ", f" {f} /c "))
cut = lambda f: (lambda c: re.sub(rf" {f}(?= )", "", c))
V = [("base", lambda c: c, 6), ("j4", lambda c: c, 4), ("j5", lambda c: c, 5), ("j8", lambda c: c, 8), ("no Z7", cut("/Z7"), 6), ("no Brepro", cut("/Brepro"), 6), ("no W4", lambda c: c.replace("/W4", "/W0"), 6), ("no showIncludes", cut("/showIncludes"), 6), ("GS-", add("/GS-"), 6)]
if msvc:
    V += [("Zc:inline", add("/Zc:inline"), 6), ("cgthreads1", add("/cgthreads1"), 6), ("cgthreads1 j4", add("/cgthreads1"), 4), ("cgthreads8 j4", add("/cgthreads8"), 4), ("Zc:inline cgthreads1", add("/Zc:inline /cgthreads1"), 6), ("no FC", cut("/FC"), 6), ("caret off", cut("/diagnostics:caret"), 6)]
    V += [("no RTC1", cut("/RTC1"), 6)] if CFG == "debug" else [("Ob1", lambda c: c.replace("/Ob2", "/Ob1"), 6), ("Ob3", lambda c: c.replace("/Ob2", "/Ob3"), 6), ("O1", lambda c: c.replace("/O2 /Ob2", "/O1"), 6), ("Od", lambda c: c.replace("/O2 /Ob2", "/Od"), 6), ("no Gw", cut("/Gw"), 6), ("d2FH4-", add("/d2FH4-"), 6), ("d2SSAOptimizer-", add("/d2SSAOptimizer-"), 6), ("Zs", add("/Zs"), 6)]
else:
    V += [("ghash", add("-gcodeview-ghash"), 6), ("no column", add("-gno-column-info"), 6), ("line tables", lambda c: c.replace("/Z7", "-gline-tables-only"), 6), ("pch-codegen", add("/clang:-fpch-codegen"), 6), ("no instantiate", add("/clang:-fno-pch-instantiate-templates"), 6), ("no ms-ext checks", add("/Zc:dllexportInlines-"), 6), ("simplified names", add("/clang:-gsimple-template-names"), 6)]
    if CFG == "release": V += [("Ob1", lambda c: c.replace("/Ob2", "/Ob1"), 6), ("Od", lambda c: c.replace("/O2 /Ob2", "/Od"), 6)]
for rep in range(2):
    for name, e, j in V: run(name, e, j)
