#!/usr/bin/env python3
"""Checks module dependency rules (Doc 11 §11.3) against tools/layers.toml.

Rules:
  1. A file in src/<m>/ may include <cmakeplus/<n>/...> only if layer(n) < layer(m),
     n == m, or "m -> n" is listed under [allow].
  2. No file may include another module's private detail/ headers
     (a relative include that leaves its own module directory).
  3. OS headers (windows.h, unistd.h, ...) only inside platform/win32 and
     platform/posix.
  4. No "TODO" comment without an issue link in src/ (Doc 16, A8). TODO in
     string literals is output text (`import cmake` writes TODO comments
     into the manifests it drafts), not a code comment.

Exit code 0 if clean, 1 with a list of violations otherwise.
"""
import pathlib
import re
import sys
import tomllib

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
INCLUDE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]')
TODO = re.compile(r"(//|/\*|^\s*\*).*\bTODO\b(?!.*(https?://|#\d+))")


def module_of(path: pathlib.Path) -> str:
    return path.relative_to(SRC).parts[0]


def main() -> int:
    cfg = tomllib.loads((ROOT / "tools" / "layers.toml").read_text())
    layers = cfg["layers"]
    allow = {tuple(p.replace(" ", "").split("->")) for p in cfg["allow"]["pairs"]}
    os_headers = set(cfg["os_headers"]["headers"])
    os_dirs = [ROOT / d for d in cfg["os_headers"]["allowed_dirs"]]
    errors = []
    files = [p for p in SRC.rglob("*") if p.suffix in (".hpp", ".cpp", ".h")]
    for f in sorted(files):
        mod = module_of(f)
        if mod not in layers:
            errors.append(f"{f.relative_to(ROOT)}: module '{mod}' is not listed in tools/layers.toml")
            continue
        for lineno, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            loc = f"{f.relative_to(ROOT)}:{lineno}"
            if TODO.search(line):
                errors.append(f"{loc}: TODO without an issue link")
            m = INCLUDE.match(line)
            if not m:
                continue
            kind, target = m.groups()
            if kind == "<" and target.startswith("cmakeplus/"):
                dep = target.split("/")[1]
                if dep not in layers:
                    errors.append(f"{loc}: include of unknown module '{dep}'")
                elif dep != mod and layers[dep] >= layers[mod] and (mod, dep) not in allow:
                    errors.append(
                        f"{loc}: '{mod}' (layer {layers[mod]}) must not include '{dep}' (layer {layers[dep]})")
                if "/detail/" in target:
                    errors.append(f"{loc}: detail headers are private to their module")
            elif kind == '"':
                resolved = (f.parent / target).resolve()
                try:
                    other = module_of(resolved)
                except ValueError:
                    other = mod
                if other != mod:
                    errors.append(f"{loc}: relative include reaches into module '{other}'")
            elif kind == "<" and target in os_headers:
                if not any(d in f.parents for d in os_dirs):
                    errors.append(f"{loc}: OS header <{target}> outside platform/win32|posix")
    for e in errors:
        print(e)
    if errors:
        print(f"\n{len(errors)} layering violation(s)")
        return 1
    print(f"layering ok: {len(files)} files checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
