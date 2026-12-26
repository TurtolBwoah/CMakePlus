# where the time of one small step goes
def med(name, cmd, cwd, ev):
    x = [sh(cmd, cwd=cwd, env=ev)[0] * 1000 for _ in range(15)]
    print(f"EXP {tc} | {name} | {statistics.median(x):.1f} ({min(x):.1f})", flush=True)
root = tools[1].root
nj = open(os.path.join(root, "out", "debug", "build.ninja"), encoding="utf-8").read()
blocks = [b for b in nj.split("\nbuild ")[1:]]
def cmd(kind, has):
    for b in blocks:
        first, *rest = b.split("\n")
        if f": {kind}" in first and has in first:
            c = next(l for l in rest if l.startswith("  cmd = "))[8:].replace("$$", "$")
            w = next((l[12:] for l in rest if l.startswith("  wrapper = ")), "")
            return c[len(w):].strip() if w else c
ev = dict(e, PATH=e["PATH"])
print("vars", {k: v for k, v in ev.items() if k in ("CC", "CXX")})
for kind, has in (("compile", "s49.obj"), ("archive", "lib019"), ("link", "app")):
    c = cmd(kind, has); print(kind, c[:600]); med(kind, c, root, ev)
    if kind == "link":
        rsp = os.path.join(root, re.search(r"@(\S+\.rsp)", c).group(1)); print(open(rsp, encoding="utf-8", errors="replace").read()[:900])
for x in ("lib.exe", "link.exe", "llvm-lib.exe", "lld-link.exe", "cl.exe", "clang-cl.exe", "cmd.exe /c exit"):
    if shutil.which(x.split()[0], path=ev["PATH"]): med("start " + x, shutil.which(x.split()[0], path=ev["PATH"]) + (" /?" if " " not in x else " /c exit"), root, ev)
med("start ninja --version", os.path.join(src, "bin-new", "ninja.exe") + " --version", root, ev)
med("start cmakeplus --version", exe("new") + " --version", root, ev)
med("ninja noop", os.path.join(src, "bin-new", "ninja.exe") + " -f out/debug/build.ninja -d stats", root, ev)
print(sh(os.path.join(src, "bin-new", "ninja.exe") + " -f out/debug/build.ninja -d stats", cwd=root, env=ev)[1][:1500])
