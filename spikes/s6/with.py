"""Temporary: with.py protobuf <kestrel>: --with on a real project; two cores here, the other two behind Windows' SSH server."""
from pathlib import Path
import sys
here = Path(__file__).resolve().parent
exec(compile((here / "timing.py").read_text().split("copies = {")[0], str(here / "timing.py"), "exec"))
exec((here / "ssh.py").read_text().split("W = Path")[1].split("; W.mkdir()\n", 1)[1].split("n = 40")[0].replace("home = Path", "home_ = Path").replace("(home /", "(home_ /").replace("; home.mkdir", "; home_.mkdir"))
sh("Get-Process sshd | % { $_.ProcessorAffinity = 12 }; Get-Process sshd | % ProcessorAffinity")
import ctypes
k = ctypes.windll.kernel32; k.GetCurrentProcess.restype = ctypes.c_void_p
k.SetProcessAffinityMask(ctypes.c_void_p(k.GetCurrentProcess()), ctypes.c_size_t(3))
time.sleep(0.5)
def built(what, store, *args, keep=False):
    shutil.rmtree(one / "out", ignore_errors=True)
    t = time.time(); seen = 0
    p = subprocess.Popen([kestrel, "--log=debug", "build", "-j2", *args], cwd=one, env=dict(env, KESTREL_CACHE_DIR=str(W / store)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    for l in p.stdout:
        if "desk" in l or "PCH" in l or "time: " in l and " ms" in l or l.startswith("cache:"): print(f"     {time.time() - t:6.1f}", l.strip()[:200])
    print(f"{what:40} {time.time() - t:6.2f} s rc={p.wait()}", flush=True)
helper = Path.home() / "AppData/Local/kestrel/helper"
built("warm up", "s0")
built("two cores", "s1")
built("two cores and desk", "s2", "--with", "desk")
built("the same, desk knows the files", "s3", "--with", "desk")
built("the same again", "s4", "--with", "desk")
