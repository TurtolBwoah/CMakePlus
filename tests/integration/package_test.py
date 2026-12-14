#!/usr/bin/env python3
"""tools/package.py (Doc 12 M6): the zip has the release layout, the
cmakeplus inside it builds a project with the ninja next to it, two runs give
the same bytes, and the scoop/winget manifests carry the zip's URL and hash.
Exit code 77 (skipped) without cmake."""
import argparse
import json
import os
import shutil
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
import package  # noqa: E402


class Failure(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Failure(msg)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--config", default="")
    a = ap.parse_args()
    if not shutil.which("cmake"):
        print("cmake not found; skipping")
        return 77
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    tool = os.path.join(HERE, "..", "..", "tools", "package.py")
    try:
        outs = []
        for n in (1, 2):
            out = os.path.join(a.work, f"dist{n}")
            cmd = [sys.executable, tool, "--build", a.build, "--out", out] + (["--config", a.config] if a.config else [])
            r = subprocess.run(cmd, capture_output=True, text=True)
            check(r.returncode == 0, f"package.py failed:\n{r.stdout}{r.stderr}")
            outs.append(out)
        zips = [f for f in os.listdir(outs[0]) if f.endswith(".zip")]
        check(len(zips) == 1, f"expected one zip: {os.listdir(outs[0])}")
        zname = zips[0]
        with open(os.path.join(outs[0], zname), "rb") as f1, open(os.path.join(outs[1], zname), "rb") as f2:
            check(f1.read() == f2.read(), "two packaging runs gave different zips")
        root = zname[:-4]
        exe = ".exe" if os.name == "nt" else ""
        with zipfile.ZipFile(os.path.join(outs[0], zname)) as z:
            names = set(z.namelist())
            for want in (f"bin/cmakeplus{exe}", f"bin/ninja{exe}", "LICENSE", "README.md",
                         "schemas/cmakeplus-1.schema.json", "licenses/ninja.txt", "licenses/blake3.txt", "licenses/tomlplusplus.txt"):
                check(f"{root}/{want}" in names, f"zip lacks {want}: {sorted(names)}")
            z.extractall(os.path.join(a.work, "unzipped"))
        with open(os.path.join(outs[0], zname + ".sha256"), encoding="utf-8") as f:
            line = f.read().split()
        check(line[0] == package.sha256(os.path.join(outs[0], zname)) and line[1] == zname, f"bad .sha256: {line}")

        # The unzipped cmakeplus finds the ninja next to it (no PATH, no CMAKEPLUS_NINJA).
        bindir = os.path.join(a.work, "unzipped", root, "bin")
        if os.name != "nt":
            for f in os.listdir(bindir):
                os.chmod(os.path.join(bindir, f), 0o755)  # extractall drops the mode bits
        proj = os.path.join(a.work, "proj")
        os.makedirs(os.path.join(proj, "src"))
        with open(os.path.join(proj, "cmakeplus.toml"), "w", encoding="utf-8") as f:
            f.write('format = 1\n[project]\nname = "p"\n[target.app]\ntype = "executable"\nsources = ["src/*.cpp"]\n')
        with open(os.path.join(proj, "src", "main.cpp"), "w", encoding="utf-8") as f:
            f.write("int main() { return 0; }\n")
        env = {k: v for k, v in os.environ.items() if k != "CMAKEPLUS_NINJA"}

        def ninja_used(cmakeplus):
            r = subprocess.run([cmakeplus, "-C", proj, "doctor"], capture_output=True, text=True, env=env)
            for line in r.stdout.splitlines():
                if line.strip().startswith("path") and "ninja" in line:
                    return line.split(None, 1)[1].strip()
            return f"(none in doctor output)\n{r.stdout}{r.stderr}"

        packaged = os.path.join(bindir, "cmakeplus" + exe)
        check(os.path.samefile(ninja_used(packaged), os.path.join(bindir, "ninja" + exe)),
              f"the packaged cmakeplus uses {ninja_used(packaged)}")
        r = subprocess.run([packaged, "-C", proj, "build"], capture_output=True, text=True, env=env)
        check(r.returncode == 0, f"the packaged cmakeplus failed to build:\n{r.stdout}{r.stderr}")

        # A symlink to cmakeplus (how winget installs portable apps) still finds ninja.
        if os.name != "nt":
            link_dir = os.path.join(a.work, "links")
            os.makedirs(link_dir)
            link = os.path.join(link_dir, "cmakeplus")
            os.symlink(packaged, link)
            check(os.path.samefile(ninja_used(link), os.path.join(bindir, "ninja")),
                  f"through a symlink cmakeplus uses {ninja_used(link)}")

        # Windows manifests (generated here from a stand-in zip name and hash).
        mdir = os.path.join(a.work, "manifests")
        os.makedirs(mdir)
        digest = "ab" * 32
        paths = package.write_manifests(mdir, "1.2.3", os.path.join(mdir, "cmakeplus-1.2.3-windows-x64.zip"),
                                        digest, "x64", "https://example.com/rel/v{version}")
        with open(paths[0], encoding="utf-8") as f:
            scoop = json.load(f)
        arch = scoop["architecture"]["64bit"]
        check(scoop["version"] == "1.2.3", scoop)
        check(arch["url"] == "https://example.com/rel/v1.2.3/cmakeplus-1.2.3-windows-x64.zip", arch)
        check(arch["hash"] == digest and arch["extract_dir"] == "cmakeplus-1.2.3-windows-x64", arch)
        check(scoop["bin"] == "bin\\cmakeplus.exe", scoop["bin"])
        wfiles = sorted(os.listdir(paths[1]))
        check(len(wfiles) == 3, wfiles)
        with open(os.path.join(paths[1], "TurtolBwoah.CMakePlus.installer.yaml"), encoding="utf-8") as f:
            inst = f.read()
        check("InstallerSha256: " + digest.upper() in inst, inst)
        check("RelativeFilePath: cmakeplus-1.2.3-windows-x64\\bin\\cmakeplus.exe" in inst, inst)
        check("@" not in "".join(open(os.path.join(paths[1], w), encoding="utf-8").read() for w in wfiles),
              "an @PLACEHOLDER@ was left in a winget manifest")
    except Failure as e:
        print(f"FAIL: {e}")
        return 1
    print("package: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
