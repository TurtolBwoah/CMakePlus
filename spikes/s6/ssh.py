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
n = 40
root = W / "p"; (root / "src").mkdir(parents=True)
(root / "kestrel.toml").write_text('format = 1\n[project]\nname = "p"\n[cache]\nbackend = "kestrel"\nportable = true\n[target.app]\ntype = "executable"\nsources = ["src/*.cpp"]\n')
for i in range(n):
    (root / f"src/s{i}.cpp").write_text(f"#include <map>\n#include <regex>\n#include <string>\nint s{i}() {{ std::map<int, std::string> m{{{{{i}, \"a\"}}}}; return std::regex_match(m[{i}], std::regex(\"[a-z]+\")) ? 1 : 0; }}\n")
(root / "src/main.cpp").write_text("#include <cstdio>\n" + "".join(f"int s{i}();\n" for i in range(n)) + "int main() { std::printf(\"%d\", " + "+".join(f"s{i}()" for i in range(n)) + "); }\n")
time.sleep(0.5)
PS = "Get-CimInstance Win32_Process | ? { $_.Name -match '^(ssh|sshd|cmd|powershell|kestrel|conhost)' } | % { \"$($_.ProcessId) $($_.ParentProcessId) $($_.Name) $($_.CommandLine.Substring(0,[Math]::Min(90,$_.CommandLine.Length)))\" }; Get-ChildItem -Recurse $env:LOCALAPPDATA\\kestrel\\helper | Select -First 20 | % { \"$($_.FullName) $($_.Length)\" }"
for name, args in (("one core", ["-j1"]), ("one core and desk", ["-j1", "--with", "desk"]), ("again, from its cache", ["-j1", "--with", "desk"]), ("a host that is not there", ["-j4", "--with", "nobody"])):
    shutil.rmtree(root / "out", ignore_errors=True)
    env = dict(os.environ, KESTREL_CACHE_DIR=str(W / name.replace(" ", "-")), KESTREL_CACHE_VERIFY="0", KESTREL_TOOLCHAIN="msvc")
    t = time.time(); log = W / "log"
    with open(log, "w") as f: p = subprocess.Popen([kestrel, "build", "--log=debug", *args], cwd=root, env=env, stdin=subprocess.DEVNULL, stdout=f, stderr=f)
    try: p.wait(12)
    except subprocess.TimeoutExpired:
        if "desk" in args or "nobody" in args: sh(PS, ok=False)
    try: p.wait(100)
    except subprocess.TimeoutExpired: print("HANGS"); sh(PS, ok=False); subprocess.run(["taskkill", "/F", "/T", "/PID", str(p.pid)], capture_output=True)
    print(f"{name}: {time.time() - t:.1f} s rc={p.returncode}", *[l[:200] for l in log.read_text(errors="replace").splitlines() if "CXX" not in l and "__cache" not in l][-12:], sep="\n   ", flush=True)
sh("Get-Process kestrel,ssh -ErrorAction SilentlyContinue | Select Name,Id", ok=False)
