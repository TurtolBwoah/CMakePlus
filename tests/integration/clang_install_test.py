#!/usr/bin/env python3
"""Windhover Clang (tools/clang-fork): `wind toolchain install` checks the
download's SHA-256 and installs it, discovery then prefers it, and a terminal
build without it asks to install it, then "are you sure?" before going without
it. Uses a stand-in archive whose clang/clang++ forward to the system Clang.
Exit code 77 (skipped) off Linux x64 or without clang, curl or tar."""
import argparse
import hashlib
import os
import platform
import select
import shutil
import subprocess
import sys

if sys.platform != "linux":
    sys.exit(77)  # the tuned Clang is Linux x64 only; pty is POSIX-only
import pty  # noqa: E402
import tarfile

VERSION = "23.1.7-4"


class Failure(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Failure(msg)


def run(cmd, env, cwd):
    return subprocess.run(cmd, env=env, cwd=cwd, capture_output=True, text=True, stdin=subprocess.DEVNULL)


def run_tty(cmd, env, cwd, answers):
    """Runs cmd on a pseudo-terminal, typing `answers`; returns (code, output)."""
    master, slave = pty.openpty()
    p = subprocess.Popen(cmd, env=env, cwd=cwd, stdin=slave, stdout=slave, stderr=slave, close_fds=True)
    os.close(slave)
    os.write(master, answers.encode())
    out = b""
    while True:
        r, _, _ = select.select([master], [], [], 120)
        if not r:
            p.kill()
            raise Failure(f"{cmd} hung; output so far:\n{out.decode(errors='replace')}")
        try:
            chunk = os.read(master, 4096)
        except OSError:
            break
        if not chunk:
            break
        out += chunk
    os.close(master)
    return p.wait(), out.decode(errors="replace")


def make_archive(work):
    root = os.path.join(work, "pkg", f"kestrel-clang-{VERSION}")
    os.makedirs(os.path.join(root, "bin"))
    tools = {"clang": shutil.which("clang"), "clang++": shutil.which("clang++"),
             "llvm-ar": shutil.which("llvm-ar") or shutil.which("ar")}
    for name, real in tools.items():
        path = os.path.join(root, "bin", name)
        with open(path, "w") as f:
            f.write(f'#!/bin/sh\nexec "{real}" "$@"\n')
        os.chmod(path, 0o755)
    archive = os.path.join(work, f"kestrel-clang-{VERSION}-linux-x64.tar.xz")
    with tarfile.open(archive, "w:xz") as t:
        t.add(root, arcname=os.path.basename(root))
    with open(archive, "rb") as f:
        return archive, hashlib.sha256(f.read()).hexdigest()


def make_project(d, prefer=None):
    os.makedirs(os.path.join(d, "src"))
    with open(os.path.join(d, "windhover.toml"), "w") as f:
        f.write('format = 1\n\n[project]\nname = "hello"\nversion = "0.1.0"\n\n')
        if prefer:
            f.write(f'[toolchain]\nprefer = {prefer}\n\n')
        f.write('[target.hello]\ntype = "executable"\nsources = ["src/*.cpp"]\n')
    with open(os.path.join(d, "src", "main.cpp"), "w") as f:
        f.write('#include <cstdio>\nint main() { std::puts("hi"); }\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wind", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        print("Windhover Clang is offered on Linux x64 only; skipping")
        return 77
    if not all(shutil.which(t) for t in ("clang", "clang++", "curl", "tar", "g++")):
        print("needs clang, g++, curl and tar; skipping")
        return 77
    cmp = os.path.abspath(a.wind)
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    archive, sha = make_archive(work)
    base_env = {k: v for k, v in os.environ.items()
                if k not in ("WINDHOVER_TOOLCHAIN", "WINDHOVER_CLANG_DIR", "WINDHOVER_CLANG_AUTO_INSTALL",
                             "XDG_DATA_HOME", "CC", "CXX")}
    base_env["WINDHOVER_CLANG_URL"] = "file://" + archive

    def env_for(home, sha256=sha):
        e = dict(base_env, HOME=home, WINDHOVER_CLANG_SHA256=sha256)
        os.makedirs(home, exist_ok=True)
        return e

    installed = lambda home: os.path.join(home, ".local", "share", "windhover", "clang", VERSION)
    try:
        # 1. A wrong checksum installs nothing.
        home = os.path.join(work, "home1")
        r = run([cmp, "toolchain", "install"], env_for(home, "0" * 64), work)
        check(r.returncode == 2 and "checksum" in r.stderr, f"bad checksum not refused:\n{r.stdout}{r.stderr}")
        check(not os.path.exists(installed(home)), "a download with a bad checksum was installed")

        # 2. The right one installs, and discovery prefers it.
        r = run([cmp, "toolchain", "install"], env_for(home), work)
        check(r.returncode == 0, f"toolchain install failed:\n{r.stdout}{r.stderr}")
        check(os.path.exists(os.path.join(installed(home), "bin", "clang++")), "clang++ not installed")
        proj = os.path.join(work, "p1")
        make_project(proj)
        r = run([cmp, "doctor"], env_for(home), proj)
        check(r.returncode == 0 and installed(home) in r.stdout + r.stderr,
              f"doctor does not show Windhover Clang:\n{r.stdout}{r.stderr}")
        r = run([cmp, "build"], env_for(home), proj)
        check(r.returncode == 0, f"build with Windhover Clang failed:\n{r.stdout}{r.stderr}")

        # 3. Scripts (no terminal) fall back to the system compiler without asking.
        home = os.path.join(work, "home2")
        proj = os.path.join(work, "p2")
        make_project(proj)
        r = run([cmp, "build"], env_for(home), proj)
        check(r.returncode == 0 and "Install Windhover Clang" not in r.stderr, f"non-terminal build:\n{r.stdout}{r.stderr}")
        check(not os.path.exists(installed(home)), "installed without being asked")

        # 4. Terminal: "no", then "yes, build without it": declined and remembered.
        code, out = run_tty([cmp, "build"], env_for(home), proj, "n\ny\n")
        check(code == 0, f"declining build failed:\n{out}")
        check("Install Windhover Clang now?" in out and "Are you sure" in out and "heavily recommended" in out,
              f"prompts missing:\n{out}")
        check(not os.path.exists(installed(home)), "installed after declining twice")
        code, out = run_tty([cmp, "build"], env_for(home), proj, "")
        check(code == 0 and "Install Windhover Clang" not in out, f"asked again after declining:\n{out}")

        # 5. Terminal: "no", then "no, I'm not sure": installs.
        home = os.path.join(work, "home3")
        code, out = run_tty([cmp, "build"], env_for(home), proj, "n\nn\n")
        check(code == 0 and os.path.exists(os.path.join(installed(home), "bin", "clang++")),
              f"second-chance install failed:\n{out}")

        # 6. [toolchain] prefer without windhover-clang opts out: no prompt.
        home = os.path.join(work, "home4")
        proj = os.path.join(work, "p3")
        make_project(proj, '["gcc"]')
        code, out = run_tty([cmp, "build"], env_for(home), proj, "")
        check(code == 0 and "Install Windhover Clang" not in out, f"asked despite [toolchain] prefer:\n{out}")
    except Failure as e:
        print(f"FAILED: {e}")
        return 1
    print("clang install test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
