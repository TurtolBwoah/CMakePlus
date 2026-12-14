#!/usr/bin/env python3
"""Differential check of the token-position hash (Doc 19 P3).

Mutates translation units of a built project at random (whitespace, comment
text, comment markers, line splices, quotes) and, whenever the hash says a
mutation changed nothing, compiles both versions and requires identical
objects. A difference means the cutoff would skip a needed compile.

Usage:
  token_cutoff_diff.py --cmakeplus BIN --compile-commands FILE [--runs N --seed N]

Run it on a scratch copy: it writes a mutated copy next to each source it picks.
"""
import argparse
import json
import os
import random
import shlex
import subprocess
import sys
import tempfile

SNIPPETS = [" ", "\t", "\n", "// c", "/* c */", "/*", "*/", "\\\n", "'", '"', "x", "#", "R\"(", ")\"", "\r\n"]


def token_hash(cmakeplus, path):
    out = subprocess.run([cmakeplus, "__token-hash", path], capture_output=True, text=True).stdout
    return out.split(" ", 1)[0]


def mutate(text, rng):
    # Mostly edits inside or next to comments, where the hash should hold.
    comments = [i for i in range(len(text) - 1) if text[i:i + 2] in ("//", "/*")]
    if comments and rng.random() < 0.6:
        at = rng.choice(comments) + 2 + rng.randrange(0, 8)
    else:
        at = rng.randrange(len(text) + 1)
    at = min(at, len(text))
    if rng.random() < 0.3 and at < len(text):
        return text[:at] + text[at + rng.randint(1, 3):]
    return text[:at] + rng.choice(SNIPPETS) + text[at:]


def compile_obj(entry, src, obj):
    args = entry["arguments"] if "arguments" in entry else shlex.split(entry["command"])
    out = []
    skip = False
    for a in args:
        if skip:
            skip = False
            continue
        if a in ("-o", "-MF"):
            skip = True
            continue
        if a in ("-MD", "-MMD") or a == entry["file"] or os.path.abspath(os.path.join(entry["directory"], a)) == entry["file"]:
            continue
        out.append(a)
    p = subprocess.run(out + ["-c", src, "-o", obj], cwd=entry["directory"], capture_output=True)
    return p.returncode == 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmakeplus", required=True)
    ap.add_argument("--compile-commands", required=True)
    ap.add_argument("--runs", type=int, default=200)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    with open(a.compile_commands, encoding="utf-8") as f:
        entries = [e for e in json.load(f) if e["file"].endswith((".cpp", ".c", ".cc"))]
    same = compiled = 0
    tmp = tempfile.mkdtemp()
    for run in range(a.runs):
        e = rng.choice(entries)
        src = os.path.join(e["directory"], e["file"]) if not os.path.isabs(e["file"]) else e["file"]
        with open(src, encoding="utf-8", errors="surrogateescape", newline="") as f:
            text = f.read()
        base, ext = os.path.splitext(src)
        a_path, b_path = f"{base}.tokfuzz_a{ext}", f"{base}.tokfuzz_b{ext}"
        mutated = mutate(text, rng)
        for p, t in ((a_path, text), (b_path, mutated)):
            with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
                f.write(t)
        ha, hb = token_hash(a.cmakeplus, a_path), token_hash(a.cmakeplus, b_path)
        if ha == hb and ha != "-":
            same += 1
            # One source and object path for both: debug info names them
            # (and split DWARF hashes the names into the unit id).
            obj = os.path.join(tmp, "x.o")
            src_t = f"{base}.tokfuzz{ext}"
            objs = []
            for p in (a_path, b_path):
                with open(p, "rb") as x, open(src_t, "wb") as y:
                    y.write(x.read())
                if not compile_obj(e, src_t, obj):
                    break
                with open(obj, "rb") as x:
                    objs.append(x.read())
            os.remove(src_t)
            if len(objs) == 2:
                compiled += 1
                da, db = objs
                if da != db:
                    print(f"MISMATCH run {run}: {src}\n--- diff of sources:")
                    subprocess.run(["diff", a_path, b_path])
                    sys.exit(1)
        for p in (a_path, b_path):
            os.remove(p)
    print(f"token cutoff diff: {a.runs} mutations, {same} kept the hash, {compiled} compiled pairs, 0 mismatches")


if __name__ == "__main__":
    main()
