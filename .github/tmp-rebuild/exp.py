from concurrent.futures import ThreadPoolExecutor
t0 = tools[len(versions) - 1]; root = t0.root
def med(name, f, k=9):
    v = sorted(f() * 1000 for _ in range(k)); print(f"EXP {name}: median {v[k//2]:.0f} min {v[0]:.0f} ms", flush=True)
ninja = os.path.join(src, "bin-" + versions[-1], "ninja.exe")
cmds = [l for l in sh([ninja, "-f", "out/debug/build.ninja", "-t", "commands"], cwd=root)[1].splitlines()]
tail = lambda c: c.split(" -- ")[-1]
links = [tail(c) for c in cmds if "/subsystem" not in c and re.search(r"link\.exe\"? /nologo", c)]
libs = [tail(c) for c in cmds if re.search(r"lib\.exe\"? /nologo", c)]
comp = [tail(c) for c in cmds if " /c " in c]
print(links[0]); print(libs[0]); print(comp[0])
run = lambda c, en=e: subprocess.run(c, cwd=root, env=en, capture_output=True)
def t(c, en=e):
    a = time.perf_counter(); p = run(c, en); d = time.perf_counter() - a
    if p.returncode: print("exit", p.returncode, p.stdout[-300:])
    return d
plus = os.path.join(src, "bin-" + versions[-1], "cmakeplus.exe")
cmdexe = os.environ["COMSPEC"]
med("start cmd /c exit", lambda: t(f'"{cmdexe}" /c exit'))
med("start ninja --version", lambda: t([ninja, "--version"])); med("start cmakeplus --version", lambda: t([plus, "--version"]))
for tool in ("cl", "link", "lib"):
    p = shutil.which(tool, path=e["PATH"]); med(f"start {tool}", lambda: subprocess.run([p], env=e, capture_output=True) and 0 or 0) if 0 else None
    a = []
    for _ in range(9): s = time.perf_counter(); subprocess.run([p, "/nologo"], env=e, capture_output=True); a.append(time.perf_counter() - s)
    print(f"EXP start {tool}: median {sorted(a)[4]*1000:.0f} ms")
c0 = next((c for c in comp if "fp/path.cpp" in c or "lib000/src" in c or "lib000" in c), comp[0])
med("compile", lambda: t(c0)); med("compile, no /Z7", lambda: t(c0.replace(" /Z7", ""))); med("compile, no /showIncludes", lambda: t(c0.replace(" /showIncludes", "")))
med("compile behind __preserve-mtime", lambda: t(f'"{plus}" __preserve-mtime out/none.obj -- {c0}'))
l0 = libs[0]; med("lib", lambda: t(l0))
def rspvariant(c, name, change):
    m = re.search(r'@("?)([^" ]+)', c); p = os.path.join(root, m[2]); raw = open(p, "rb").read()
    text = raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else raw.decode("utf-8")
    q = p[:-4] + "-" + name + ".rsp"; open(q, "wb").write(b"\xff\xfe" + change(text).encode("utf-16-le"))
    return c.replace(m[2], os.path.relpath(q, root))
big = links[-1] if part != "self" else next((c for c in links), links[0])
L = [("as is", lambda s: s), ("no debug", lambda s: s.replace("/DEBUG:FULL", "")), ("fastlink", lambda s: s.replace("/DEBUG:FULL", "/DEBUG:FASTLINK")), ("ghash", lambda s: s.replace("/DEBUG:FULL", "/DEBUG:GHASH")),
     ("full link", lambda s: s.replace("/INCREMENTAL\r\n", "/INCREMENTAL:NO\r\n")), ("no Brepro", lambda s: s.replace("/Brepro\r\n", ""))]
def both(tag, conv):
    for i, (name, f) in enumerate(L):
        vs = [conv(rspvariant(c, f"v{tag}{i}", f)) for c in links]
        def all(j):
            a = time.perf_counter()
            with ThreadPoolExecutor(j) as ex: bad = [p for p in ex.map(run, vs) if p.returncode]
            if bad: print("   failed", bad[0].stdout[-300:])
            return time.perf_counter() - a
        all(4)
        for j in (1, 2, 4): med(f"{tag} {name}: {len(vs)} links, {j} at a time", lambda: all(j), 3)
both("tool", lambda c: c)
lld = os.path.join(os.environ["LOCALAPPDATA"], "cmakeplus", "clang")
cands = [r"C:\Program Files\LLVM\bin\lld-link.exe"] + ([os.path.join(lld, d, "bin", "lld-link.exe") for d in os.listdir(lld)] if os.path.isdir(lld) else [])
for p in cands:
    if os.path.exists(p) and "lld-link" not in links[0]: both("lld " + ("tuned" if "cmakeplus" in p else "llvm"), lambda c, p=p: re.sub(r'^("[^"]+"|\S+)', lambda m: f'"{p}"', c))
