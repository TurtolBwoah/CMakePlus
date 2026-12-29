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
        if "desk" in l or l.startswith("cache:"): print(f"     {time.time() - t:6.1f}", l.strip()[:200])
    print(f"{what:40} {time.time() - t:6.2f} s rc={p.wait()}", flush=True)

probe = W / "probe.py"
probe.write_text("""
import hashlib, os, sys, time, glob, ctypes
from pathlib import Path
def timed(what, f):
    t = time.time(); c = time.process_time(); n = f(); print(f"   {what}: {time.time() - t:.2f} s, cpu {time.process_time() - c:.2f}, {n}")
def write(d):
    d = Path(d); d.mkdir(parents=True, exist_ok=True)
    for i in range(1000):
        t = d / f"t{i}"; t.write_bytes(b"x" * 4000); os.replace(t, d / f"f{i}.h")
    return 1000
def read(d): return sum(len(Path(d, f"f{i}.h").read_bytes()) for i in range(1000))
def dlls():
    n = 0
    for f in glob.glob(sys.argv[1] + "/*.dll"): b = open(f, "rb").read(); hashlib.sha256(b).digest(); n += len(b)
    return n
k = ctypes.windll.kernel32; k.GetCurrentProcess.restype = ctypes.c_void_p
if len(sys.argv) > 2: k.SetPriorityClass(ctypes.c_void_p(k.GetCurrentProcess()), 0x4000)
print("  cpus", os.cpu_count())
timed("write C", lambda: write(os.path.expanduser("~/AppData/Local/kprobe")))
timed("read C", lambda: read(os.path.expanduser("~/AppData/Local/kprobe")))
timed("write D", lambda: write("D:/kprobe"))
timed("read D", lambda: read("D:/kprobe"))
timed("hash cl", dlls); timed("hash cl again", dlls)
""")
import glob
cldir = glob.glob(r"C:/Program Files/Microsoft Visual Studio/2022/*/VC/Tools/MSVC/14.44*/bin/Hostx64/x64")[0]
bat = W / "p.bat"; bat.write_text(f'@"{sys.executable}" {probe} "{cldir}" %1\n')
def show(what, cmd): print(what, subprocess.run(cmd, capture_output=True, text=True).stdout, flush=True)
show("here", [str(bat)]); show("here, low", [str(bat), "low"]); show("ssh", ["ssh", "desk", str(bat)]); show("ssh, low", ["ssh", "desk", str(bat) + " low"])
sample = "$b=@{};Get-Process | % {$b[$_.Id]=$_.CPU};Start-Sleep 4;Get-Process | ? {$_.CPU -gt 0} | % {[pscustomobject]@{n=$_.Name;c=[math]::Round($_.CPU-[double]$b[$_.Id],2);a=$_.ProcessorAffinity;p=$_.PriorityClass}} | sort c -Descending | select -First 9 | % {\"$($_.n) $($_.c) $($_.a) $($_.p)\"}"
def sampled():
    time.sleep(5)
    for k in range(3): show(f"after {time.time() - T:.0f} s", ["powershell", "-NoProfile", "-Command", sample])
import threading; T = time.time()
threading.Thread(target=sampled).start(); built("two cores and desk", "s2", "--with", "desk")
time.sleep(3); real = Path.home() / "AppData/Local/kestrel"; shutil.rmtree(real / "helper", ignore_errors=True); Path("D:/khelper").mkdir()
sh(f'cmd /c mklink /J "{real}\\helper" D:\\khelper')
built("helper's files on D", "s3", "--with", "desk"); built("the same again", "s4", "--with", "desk")
