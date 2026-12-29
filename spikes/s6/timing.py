"""Temporary: timing.py <project> <kestrel>: portable cache keys with MSVC on a real project."""
import os, re, shutil, subprocess, sys, tarfile, time, urllib.request
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench/three-tools"))
import compare

name, kestrel = sys.argv[1], str(Path(sys.argv[2]).resolve())
W = Path("D:/t" if os.name == "nt" else "/tmp/w/timing"); shutil.rmtree(W, ignore_errors=True); W.mkdir(parents=True)
env = dict(os.environ, GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="core.autocrlf", GIT_CONFIG_VALUE_0="false", KESTREL_CACHE_VERIFY="0", KESTREL_BACKGROUND="0", LOCALAPPDATA=str(W / "home"), XDG_CACHE_HOME=str(W / "home"))
if os.name == "nt": env["KESTREL_TOOLCHAIN"] = "msvc"

def vcvars():
    vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe", "-latest", "-property", "installationPath"], capture_output=True, text=True).stdout.strip()
    out = subprocess.run(f'call "{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', shell=True, capture_output=True, text=True).stdout
    return dict(l.split("=", 1) for l in out.splitlines() if "=" in l)

def run(what, cwd, *cmd, ok=True, **e):
    t = time.perf_counter()
    p = subprocess.run([str(c) for c in cmd], cwd=cwd, env=dict(env, **e), capture_output=True, text=True, errors="replace")
    t = time.perf_counter() - t; out = p.stdout + p.stderr
    if what:
        print(f"{what:58} {t:7.2f} s rc={p.returncode} CXX {out.count('CXX ')} PCH {out.count('PCH ')} LINK {out.count('LINK ')} | {' '.join(re.findall(r'cache: .*', out))[:150]}", flush=True)
    bad = [l for l in out.splitlines() if "LNK4" in l or "mismatch" in l]
    if bad: print("   ", len(bad), "x", bad[0][:300])
    if p.returncode and ok: print(out[-2500:]); sys.exit(1)
    return out

if name == "protobuf":
    src, flags = compare.fetch("protobuf", W), compare.PROJECTS["protobuf"]["cmake"]
    header, source = "src/google/protobuf/message.h", "src/google/protobuf/text_format.cc"
else:
    with urllib.request.urlopen("https://github.com/facebook/rocksdb/archive/refs/tags/v8.9.1.tar.gz") as r: (W / "r.tgz").write_bytes(r.read())
    with tarfile.open(W / "r.tgz") as t: t.extractall(W, filter="data")
    src = W / "rocksdb-8.9.1"
    flags = ["-DWITH_GFLAGS=OFF", "-DWITH_TESTS=OFF", "-DWITH_BENCHMARK_TOOLS=OFF", "-DWITH_TOOLS=OFF", "-DWITH_CORE_TOOLS=OFF", "-DROCKSDB_BUILD_SHARED=OFF", "-DFAIL_ON_WARNINGS=OFF"]
    header, source = "include/rocksdb/slice.h", "db/db_impl/db_impl.cc"
one = W / "one" / "project"; shutil.copytree(src, one)
e = dict(vcvars()) if os.name == "nt" else {}
run("", one, "cmake", "-S", ".", "-B", "cm", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Debug", *flags, **e)
run("", one, kestrel, "import", "cmake", "cm", "--force")
m = one / "kestrel.toml"; text = m.read_text(encoding="utf-8").replace('"cm/version.rc", ', "")
assert "[cache]" not in text
off = text + '\n[cache]\nbackend = "kestrel"\nportable = false\n'; on = off.replace("portable = false", "portable = true")
m.write_text(on, encoding="utf-8")
(one / ".gitignore").write_text("out/\n.kestrel/\n")
copies = {n: W / n / "deeper" / "project" for n in ("two", "three", "old")}
for c in copies.values(): shutil.copytree(one, c)
(copies["old"] / "kestrel.toml").write_text(off, encoding="utf-8")
time.sleep(0.5)
S = dict(KESTREL_CACHE_DIR=str(W / "store"))
run("a folder of its own, not portable", copies["old"], kestrel, "build", KESTREL_CACHE_DIR=str(W / "store-old"))
run("first folder, empty cache, portable", one, kestrel, "build", **S)
run("second folder", copies["two"], kestrel, "build", **S)
run("  nothing to do", copies["two"], kestrel, "build", **S)
def edit(root, file, text):
    with open(root / file, "a", encoding="utf-8") as f: f.write(text)
edit(copies["two"], source, "\nint kestrelEdit() { return 1; }\n")
run("  an edited source there", copies["two"], kestrel, "build", **S)
edit(copies["two"], source, "\nint kestrelEdit2() { return 1; }\n")
run("  and another", copies["two"], kestrel, "build", **S)
run("", copies["two"], kestrel, "clean", **S)
run("the first one's results, all checked by compiling", copies["two"], kestrel, "build", **dict(S, KESTREL_CACHE_VERIFY="1"))
run("third folder", copies["three"], kestrel, "build", **S)
g = ("git", "-c", "user.name=t", "-c", "user.email=t@example.com")
for d in ("two", "three", "old"): shutil.rmtree(W / d, ignore_errors=True)
theirs = one
shutil.rmtree(theirs / "out"); shutil.rmtree(theirs / ".kestrel", ignore_errors=True)
run("", theirs, *g, "init", "-q", "-b", "main"); run("", theirs, *g, "add", "-A", "-f", "--", "."); run("", theirs, *g, "commit", "-qm", "one")
mine = W / "mine"; run("", W, *g, "clone", "-q", theirs, mine)
time.sleep(0.5)
run("a clone", mine, kestrel, "build", **S)
def push(n):
    edit(theirs, header, f"\nvoid kestrelEdit{n}();\n"); run("", theirs, *g, "commit", "-qam", f"edit {n}")
push(1); run("", mine, *g, "pull", "-q"); time.sleep(0.5)
run("after pulling a header edit, without warm", mine, kestrel, "build", **S)
mine = W / "mine2"; run("", W, *g, "clone", "-q", theirs, mine); time.sleep(0.5)  # without the history of the first
run("another clone", mine, kestrel, "build", **S)
push(2)
run("kestrel warm", mine, kestrel, "warm", **S)
run("", mine, *g, "pull", "-q"); time.sleep(0.5)
run("after pulling another header edit, with warm", mine, kestrel, "build", **S)
