"""Temporary: ssh.py <kestrel>: --with through Windows' own SSH server on this machine."""
import os, shutil, subprocess, sys, time
from pathlib import Path
kestrel = str(Path(sys.argv[1]).resolve())
W = Path("D:/s"); shutil.rmtree(W, ignore_errors=True); W.mkdir()
def sh(c, ok=True):
    p = subprocess.run(["powershell", "-NoProfile", "-Command", c], capture_output=True, text=True)
    print("$", c[:100], p.returncode, (p.stdout + p.stderr)[-3500:], flush=True)
    if ok and p.returncode: sys.exit(1)
sh("Add-WindowsCapability -Online -Name OpenSSH.Server~~~~0.0.1.0 | Out-Null; Start-Service sshd; (Get-Service sshd).Status")
key = W / "id"
subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)], check=True)
auth = r"C:\ProgramData\ssh\administrators_authorized_keys"
shutil.copy(str(key) + ".pub", auth)
sh(f'icacls "{auth}" /inheritance:r /grant "Administrators:F" /grant "SYSTEM:F"')
home = Path.home() / ".ssh"; home.mkdir(exist_ok=True)
(home / "config").write_text(f"Host desk\n  HostName 127.0.0.1\n  User {os.environ['USERNAME']}\n  IdentityFile {key.as_posix()}\n  StrictHostKeyChecking no\n")
sh("where.exe ssh; ssh -o BatchMode=yes desk hostname; ssh -o BatchMode=yes desk 'echo %LOCALAPPDATA%'")

import base64, threading
N = 9_000_000; blob = os.urandom(N)
def ps(opts, body): return f"powershell -NoProfile -NonInteractive {opts} -EncodedCommand " + base64.b64encode(body.encode("utf-16-le")).decode()
def read(size, extra=""): return ("$i=[Console]::OpenStandardInput();$o=[Console]::OpenStandardOutput();function say($s){$b=[Text.Encoding]::ASCII.GetBytes($s);$o.Write($b,0,$b.Length);$o.Flush()};say 'go..';"
    f"$n={N};$t=0;$b=New-Object byte[] {size};while($n -gt 0){{$r=$i.Read($b,0,[Math]::Min($n,$b.Length));if($r -le 0){{say \"end$n\";exit 1}};$n-=$r;$t++}};say \"all$t\"" + extra)
py = sys.executable
tests = {
  "python there": f'{py} -c "import sys;sys.stdout.write(\'go..\');sys.stdout.flush();print(\'all\',len(sys.stdin.buffer.read({N})))"',
  "ps none 1M": ps("-InputFormat None -OutputFormat Text", read(1 << 20)),
  "ps none 64K": ps("-InputFormat None -OutputFormat Text", read(1 << 16)),
  "ps none 4K": ps("-InputFormat None -OutputFormat Text", read(4096)),
  "ps no option 64K": ps("", read(1 << 16)),
  "ps text 64K": ps("-InputFormat Text -OutputFormat Text", read(1 << 16)),
  "ps cmd /c <nul-less": "cmd /c " + ps("-InputFormat None", read(1 << 16)),
}
for via in ("ssh", "direct"):
    for name, cmd in tests.items():
        t = time.time(); got = []
        argv = ["ssh", "-o", "BatchMode=yes", "desk", cmd] if via == "ssh" else cmd
        p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        def talk():
            try:
                got.append(p.stdout.read(4)); at = time.time() - t
                for k in range(0, N, 65536): p.stdin.write(blob[k:k + 65536]); got[1:] = [k]
                got.append(p.stdout.read(20)); got.append(p.stderr.read(200))
            except Exception as e: got.append(repr(e))
        th = threading.Thread(target=talk, daemon=True); th.start(); th.join(12)
        print(f"{via:6} {name:20} {time.time() - t:5.1f} s", "HANGS" if th.is_alive() else "", got, flush=True)
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(p.pid)], capture_output=True)
f = W / "blob"; f.write_bytes(blob)
sh(f'Measure-Command {{ scp -q -o BatchMode=yes {f} desk:blob2 }} | % TotalSeconds; (Get-Item ~/blob2).Length; Measure-Command {{ ssh desk exit }} | % TotalSeconds; Measure-Command {{ ssh desk "powershell -NoProfile -Command exit" }} | % TotalSeconds', ok=False)
