#!/usr/bin/env python3
"""Re-vendors Ninja's sources into third_party/ninja (Doc 11 §11.5).

Usage: python3 tools/vendor_ninja.py v1.12.1

Downloads CMakeLists.txt, COPYING, windows/ninja.manifest and every non-test
source file that the CMakeLists.txt names, plus the headers they include,
from raw.githubusercontent.com. Tests are not vendored (Ninja is tested
upstream); BUILD_TESTING is forced off when it is built as part of Windhover.
"""
import pathlib
import re
import shutil
import stat
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEST = ROOT / "third_party" / "ninja"


def fetch(tag: str, rel: str) -> bytes:
    url = f"https://raw.githubusercontent.com/ninja-build/ninja/{tag}/{rel}"
    with urllib.request.urlopen(url) as r:
        return r.read()


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    tag = sys.argv[1]
    tmp = DEST.with_name("ninja.new")
    shutil.rmtree(tmp, ignore_errors=True)
    files = {"CMakeLists.txt", "COPYING", "windows/ninja.manifest"}
    cmake = fetch(tag, "CMakeLists.txt").decode()
    files |= {f for f in re.findall(r"src/[A-Za-z0-9_./-]+", cmake) if "_test" not in f}
    pending = sorted(files)
    seen = set()
    while pending:
        rel = pending.pop()
        if rel in seen:
            continue
        seen.add(rel)
        try:
            data = fetch(tag, rel)
        except Exception as e:  # generated files such as build/browse_py.h
            print(f"skip {rel}: {e}")
            continue
        out = tmp / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(data)
        if rel.endswith((".cc", ".c", ".h")):
            for inc in re.findall(rb'#include "([^"]+)"', data):
                pending.append("src/" + inc.decode())
    (tmp / "src" / "inline.sh").chmod(0o755)
    (tmp / "VERSION").write_text(
        f"{tag} (https://github.com/ninja-build/ninja/tree/{tag}): CMakeLists.txt, COPYING, "
        "windows/ninja.manifest and the non-test sources of src/. Fetched by tools/vendor_ninja.py.\n")
    shutil.rmtree(DEST, ignore_errors=True)
    tmp.rename(DEST)
    print(f"vendored ninja {tag}: {len(seen)} files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
