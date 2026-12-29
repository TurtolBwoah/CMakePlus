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

exe = kestrel.replace("/", "\\")
start = f"$s=New-Object Diagnostics.ProcessStartInfo '{exe}','__helper';$s.UseShellExecute=$false;$p=[Diagnostics.Process]::Start($s);$p.WaitForExit();exit $p.ExitCode"
tests = {"alone": f"{exe} __helper", "from ps": ps("-InputFormat None -OutputFormat Text", start), "from ps &": ps("-InputFormat None -OutputFormat Text", f"cmd /c '{exe} __helper'")}
for what in ("a big frame", "end of input", "client killed"):
    for name, cmd in tests.items():
        t = time.time(); got = []
        p = subprocess.Popen(["ssh", "-o", "BatchMode=yes", "desk", cmd], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        def talk():
            try:
                n = int.from_bytes(p.stdout.read(8), "little"); got.append(p.stdout.read(n)); got.append(round(time.time() - t, 2))
                if what == "a big frame":
                    p.stdin.write(N.to_bytes(8, "little"))
                    for k in range(0, N, 65536): p.stdin.write(blob[k:k + 65536]); got[2:] = [k]
                if what == "client killed": p.kill()
                else:
                    if what == "end of input": p.stdin.close()
                    got.append(p.stdout.read(20)); got.append(p.stderr.read(200)); got.append(p.wait())
            except Exception as e: got.append(repr(e))
        th = threading.Thread(target=talk, daemon=True); th.start(); th.join(10)
        print(f"{what:14} {name:10} {time.time() - t:5.1f} s", "HANGS" if th.is_alive() else "", got, flush=True)
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(p.pid)], capture_output=True); time.sleep(1.5)
        r = subprocess.run(["tasklist"], capture_output=True, text=True).stdout.splitlines()
        print("    left:", [l.split()[0] + " " + l.split()[1] for l in r if l.startswith(("kestrel", "powershell", "ssh.exe"))], flush=True)
        subprocess.run(["taskkill", "/F", "/IM", "kestrel.exe"], capture_output=True)
