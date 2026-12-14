#!/usr/bin/env python3
"""Release packaging (Doc 12 M6, Doc 17 Q12): zip + scoop + winget.

Installs a built CMake+ (`cmake --install`) into a staging folder, zips it as
`cmakeplus-<version>-<os>-<arch>.zip` with a `.sha256` file next to it, and,
for Windows zips, writes the scoop manifest and the three winget manifest
files that point at the release URL.

    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
    python3 tools/package.py --build build --out dist \\
        --url-base https://github.com/OWNER/REPO/releases/download/v{version}

The version comes from `cmakeplus --version` of the installed binary, so the
manifests cannot disagree with what is inside the zip.
"""
import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TEMPLATES = os.path.join(HERE, "packaging")


def fail(msg):
    print(f"package.py: {msg}", file=sys.stderr)
    sys.exit(1)


def host_os():
    return {"Windows": "windows", "Linux": "linux", "Darwin": "macos"}.get(platform.system(), platform.system().lower())


def host_arch():
    m = platform.machine().lower()
    return {"amd64": "x64", "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}.get(m, m)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def render(name, values):
    with open(os.path.join(TEMPLATES, name), encoding="utf-8") as f:
        text = f.read()
    out = re.sub(r"@(\w+)@", lambda m: values[m.group(1)], text)
    return out


def write_zip(stage, zip_path, root_name):
    # Sorted entries and a fixed timestamp: the same files give the same zip.
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as z:
        for dirpath, dirnames, filenames in os.walk(stage):
            dirnames.sort()
            for fn in sorted(filenames):
                full = os.path.join(dirpath, fn)
                rel = os.path.relpath(full, stage).replace(os.sep, "/")
                info = zipfile.ZipInfo(f"{root_name}/{rel}", date_time=(2020, 1, 1, 0, 0, 0))
                mode = os.stat(full).st_mode
                info.external_attr = (0o755 if mode & 0o111 else 0o644) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                with open(full, "rb") as f:
                    z.writestr(info, f.read())


def write_manifests(out, version, zip_path, digest, arch, url_base):
    """The scoop manifest and the winget manifest folder for a Windows zip."""
    name = os.path.basename(zip_path)
    url = url_base.format(version=version).rstrip("/") + "/" + name
    values = {"VERSION": version, "URL": url, "SHA256": digest, "SHA256_UPPER": digest.upper(),
              "ROOT": name[:-len(".zip")], "ARCH": arch}
    scoop = json.loads(render("scoop.json.in", values))  # also checks that the result is JSON
    scoop_path = os.path.join(out, "cmakeplus.json")
    with open(scoop_path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(scoop, f, indent=4)
        f.write("\n")
    wdir = os.path.join(out, "winget", "manifests", "t", "TurtolBwoah", "CMakePlus", version)
    os.makedirs(wdir, exist_ok=True)
    for tmpl, fn in (("winget.version.yaml.in", "TurtolBwoah.CMakePlus.yaml"),
                     ("winget.installer.yaml.in", "TurtolBwoah.CMakePlus.installer.yaml"),
                     ("winget.locale.yaml.in", "TurtolBwoah.CMakePlus.locale.en-US.yaml")):
        with open(os.path.join(wdir, fn), "w", encoding="utf-8", newline="\n") as f:
            f.write(render(tmpl, values))
    return [scoop_path, wdir]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", required=True, help="a configured and built CMake+ build folder")
    ap.add_argument("--config", default=None, help="the configuration of a multi-config build (e.g. Release)")
    ap.add_argument("--out", required=True, help="where the zip and manifests go")
    ap.add_argument("--os", default=host_os())
    ap.add_argument("--arch", default=host_arch())
    ap.add_argument("--url-base", default="https://github.com/TurtolBwoah/CMakePlus/releases/download/v{version}",
                    help="release download folder; {version} is replaced")
    a = ap.parse_args()

    os.makedirs(a.out, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        stage = os.path.join(tmp, "stage")
        cmd = ["cmake", "--install", a.build, "--prefix", stage, "--strip"]
        if a.config:
            cmd += ["--config", a.config]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            fail(f"cmake --install failed:\n{r.stdout}{r.stderr}")
        exe = ".exe" if a.os == "windows" else ""
        cmakeplus = os.path.join(stage, "bin", "cmakeplus" + exe)
        ninja = os.path.join(stage, "bin", "ninja" + exe)
        for p in (cmakeplus, ninja, os.path.join(stage, "LICENSE")):
            if not os.path.isfile(p):
                fail(f"the install is missing {os.path.relpath(p, stage)}")
        if a.os == host_os():
            v = subprocess.run([cmakeplus, "--version"], capture_output=True, text=True)
            m = re.search(r"(\d+\.\d+\.\d+)", v.stdout)
            if v.returncode != 0 or not m:
                fail(f"cannot read the version from cmakeplus --version: {v.stdout}{v.stderr}")
            version = m.group(1)
        else:
            fail("cross packaging is not supported: run on the target OS")

        name = f"cmakeplus-{version}-{a.os}-{a.arch}"
        zip_path = os.path.join(a.out, name + ".zip")
        write_zip(stage, zip_path, name)
    digest = sha256(zip_path)
    with open(zip_path + ".sha256", "w", encoding="utf-8", newline="\n") as f:
        f.write(f"{digest}  {os.path.basename(zip_path)}\n")
    print(f"{zip_path}\n  sha256 {digest}")

    if a.os == "windows":
        for p in write_manifests(a.out, version, zip_path, digest, a.arch, a.url_base):
            print(p)
    return 0


if __name__ == "__main__":
    sys.exit(main())
