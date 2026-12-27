"""Idea 29: how large the scans of the SDK are and what a cold first plan costs."""
import os, shutil, subprocess, sys, time, zlib, lzma
from pathlib import Path
sys.path.insert(0, os.path.dirname(__file__))
import compare
exe = str(Path(sys.argv[1]).resolve()); mode = sys.argv[2]
work = Path("C:/w"); work.mkdir(exist_ok=True)
src = compare.fetch("protobuf", work); p = compare.PROJECTS["protobuf"]
env = dict(os.environ, CMAKEPLUS_TOOLCHAIN="msvc")
def t(cmd, show=6):
    s = time.perf_counter(); r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    print(f"{time.perf_counter()-s:7.2f} s ", " ".join(cmd[1:])[:90], r.returncode); print("\n".join(r.stdout.splitlines()[-show:]), flush=True)
cache = Path(os.environ["LOCALAPPDATA"]) / "cmakeplus"
if mode == "with":
    for f in Path("scans-in").rglob("*.bin"):
        (cache / "scans").mkdir(parents=True, exist_ok=True); shutil.copy(f, cache / "scans" / f.name); print("restored", f.name)
shutil.copy(Path(__file__).parent / "protobuf.toml", src / "cmakeplus.toml")
t([exe, "-C", str(src), "--log=debug", "graph"], 40)
t([exe, "-C", str(src), "build"])
print([str(x) for x in cache.rglob("*")][:20])
os.makedirs("scans-out", exist_ok=True)
for f in cache.rglob("*.bin"):
    b = f.read_bytes(); print(f, len(b), "zlib", len(zlib.compress(b, 9)), "lzma", len(lzma.compress(b)))
    if "scan" in str(f): shutil.copy(f, "scans-out")
shutil.rmtree(src / "out"); t([exe, "-C", str(src), "--log=debug", "graph"], 40); t([exe, "-C", str(src), "build"])
