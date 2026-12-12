#!/usr/bin/env python3
"""Checks the error index (src/diag/codes.cpp) against the sources: every
diagnostic code used in src/ has an entry, and every entry is used (or the
code is mentioned in a comment as reserved). Exit 1 with a list otherwise."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CODE = re.compile(r'"([EW]\d{4})"|\[([EW]\d{4})\]')


def main():
    index_file = ROOT / "src" / "diag" / "codes.cpp"
    indexed = set(re.findall(r'\{"([EW]\d{4})",', index_file.read_text(encoding="utf-8")))
    used = {}
    for f in sorted((ROOT / "src").rglob("*.[ch]pp")):
        if f == index_file:
            continue
        for n, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            for m in CODE.finditer(line):
                used.setdefault(m.group(1) or m.group(2), f"{f.relative_to(ROOT)}:{n}")
    problems = [f"{code} ({where}) has no entry in src/diag/codes.cpp" for code, where in sorted(used.items())
                if code not in indexed]
    problems += [f"{code} is in the error index but not used in src/" for code in sorted(indexed - used.keys())]
    for p in problems:
        print(p)
    if problems:
        return 1
    print(f"error index ok: {len(indexed)} codes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
