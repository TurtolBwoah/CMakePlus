#!/usr/bin/env python3
"""No-change build times of several cmakeplus binaries on one generated project.

  python noop.py <work dir> <cmakeplus> [<cmakeplus>...]

Binaries take turns; prints the median wall time and the phases that
`--log=debug` reports. Each binary has its own copy of the project."""
import os
import re
import statistics
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../bench/harness"))
import gen_synthetic

ROUNDS = 15
SIZES = [("small", 10, 20, 10), ("large", 40, 50, 100)]


def main():
    work, exes = sys.argv[1], [os.path.abspath(e) for e in sys.argv[2:]]
    for name, libs, tus, headers in SIZES:
        dirs = []
        for i, exe in enumerate(exes):
            d = os.path.join(work, f"{name}{i}")
            gen_synthetic.generate(d, libs, tus, headers, headers // 2, True)
            r = subprocess.run([exe, "-C", d, "build"], capture_output=True, text=True)
            if r.returncode:
                sys.exit(r.stdout[-3000:] + r.stderr[-3000:])
            subprocess.run([exe, "-C", d, "build"], capture_output=True)
            dirs.append(d)
        wall = [[] for _ in exes]
        phases = [{} for _ in exes]
        for _ in range(ROUNDS):
            for i, exe in enumerate(exes):
                t = time.perf_counter()
                r = subprocess.run([exe, "-C", dirs[i], "--log=debug", "build"], capture_output=True, text=True)
                wall[i].append((time.perf_counter() - t) * 1000)
                text = r.stdout + r.stderr
                if "no work to do" not in text:
                    sys.exit("not a no-op build:\n" + text[-3000:])
                for what, us in re.findall(r"time: (.+?) (\d+) us", text):
                    phases[i].setdefault(what, []).append(int(us) / 1000)
                for us in re.findall(r"skipping resolve and plan \((\d+) us\)", text):
                    phases[i].setdefault("prepare", []).append(int(us) / 1000)
        with open(os.path.join(dirs[0], "out", "debug", "inputs.sig"), encoding="utf-8") if os.path.exists(
                os.path.join(dirs[0], "out", "debug", "inputs.sig")) else open(os.devnull) as f:
            sigs = sum(1 for line in f if line[:2] in ("F\t", "D\t"))
        print(f"{name}: {libs * tus + 1} sources, {sigs} recorded inputs and directories")
        for i, exe in enumerate(exes):
            parts = ", ".join(f"{k} {statistics.median(v):.1f}" for k, v in phases[i].items())
            print(f"  {exe}: {statistics.median(wall[i]):.1f} ms (min {min(wall[i]):.1f}); {parts}", flush=True)


if __name__ == "__main__":
    main()
