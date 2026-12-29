#!/usr/bin/env python3
"""Reduce the result.json files of compare.py to the one file that the Benchmarks page shows.

summary.py <folder with one folder per run> <out.json> [--commit <sha>] [--url <run>] [--date <yyyy-mm-dd>]
"""
import argparse, datetime, json, statistics, sys
from pathlib import Path

NAMES = {"cmake": "CMake", "meson": "Meson", "windhover": "Windhover", "windhover-default": "Windhover Clang"}
SYSTEMS = {"win32": "Windows", "linux": "Linux"}
PROJECTS = {"abseil": "abseil", "protobuf": "protobuf", "arrow": "Apache Arrow"}
STEPS = {"noop": "Nothing changed", "source": "One source file changed", "header": "A widely used header changed"}


def medians(by_tool, value=lambda x: x):
    return {NAMES[t]: round(statistics.median(map(value, by_tool[t])), 3) for t in NAMES if t in by_tool}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--commit", default="")
    ap.add_argument("--url", default="")
    ap.add_argument("--date", default=datetime.date.today().isoformat())
    a = ap.parse_args()
    runs = []
    for f in a.folder.glob("*/result.json"):
        r = json.loads(f.read_text())
        steps = {}
        if r["edits"]:
            steps["Configure"] = medians(r["clean"], lambda x: x["configure"])
            steps.update((title, medians(r["edits"][k])) for k, title in STEPS.items())
        runs.append(dict(system=SYSTEMS[r["system"]], config=r["config"], project=PROJECTS[r["project"]],
                         compiler=r["versions"]["toolchain"].split(" (")[0], cores=r["cpus"],
                         full=medians(r["clean"], lambda x: x["configure"] + x["build"]), steps=steps))
    if not runs:
        sys.exit(f"no result.json in {a.folder}")
    runs.sort(key=lambda r: (r["system"] != "Windows", r["config"], list(PROJECTS.values()).index(r["project"])))
    a.out.write_text(json.dumps(dict(date=a.date, commit=a.commit, url=a.url, runs=runs), indent=1) + "\n")


if __name__ == "__main__":
    main()
