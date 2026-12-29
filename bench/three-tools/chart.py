#!/usr/bin/env python3
"""Draw the README's bar charts from results.json: one per system, in light and dark.

chart.py <results.json> <out folder>
"""
import json, subprocess, sys
from pathlib import Path
from xml.sax.saxutils import escape

TOOLS = ["Windhover", "CMake", "Meson"]
# text, quiet text, Windhover's bar, the other bars
THEMES = {"light": ("#1f2328", "#59636e", "#b8501c", "#afb8c1"), "dark": ("#f0f6fc", "#9198a1", "#e0793f", "#515963")}
BACKGROUND = {"light": "#ffffff", "dark": "#0d1117"}  # GitHub's
WIDTH, LEFT, RIGHT, ROW, BAR = 380, 74, 62, 19, 13


def draw(title, runs, colors):
    text, quiet, ours, others = colors
    out, y = [], 18
    out.append(f'<text x="0" y="{y}" font-size="15" font-weight="600" fill="{text}">{escape(title)}</text>')
    y += 14
    for r in runs:
        y += 18
        out.append(f'<text x="0" y="{y}" font-weight="600" fill="{text}">{escape(r["project"])}</text>')
        y += 7
        slowest = max(r["full"][t] for t in TOOLS)
        for t in TOOLS:
            s = r["full"][t]
            w = (WIDTH - LEFT - RIGHT) * s / slowest
            mine = t == "Windhover"
            label = f'fill="{text}" font-weight="600"' if mine else f'fill="{quiet}"'
            out.append(f'<text x="0" y="{y + 11}" {label}>{t}</text>')
            out.append(f'<path d="M{LEFT} {y}h{w - 3:.1f}a3 3 0 0 1 3 3v{BAR - 6}a3 3 0 0 1 -3 3h{3 - w:.1f}z" fill="{ours if mine else others}"/>')
            out.append(f'<text x="{LEFT + w + 6:.1f}" y="{y + 11}" {label}>{s:.0f} s</text>')
            y += ROW
        y += 4
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{y}" viewBox="0 0 {WIDTH} {y}" '
            'font-family="-apple-system,BlinkMacSystemFont,Segoe UI,Helvetica,Arial,sans-serif" font-size="13">\n'
            + "\n".join(out) + "\n</svg>\n")


def main():
    # Results from before the rename say Kestrel.
    data, folder = json.loads(Path(sys.argv[1]).read_text().replace('"Kestrel', '"Windhover')), Path(sys.argv[2])
    for system in ("Windows", "Linux"):
        runs = [r for r in data["runs"] if r["system"] == system and r["config"] == "debug"]
        for theme, colors in THEMES.items():
            title = f"{system}, {runs[0]['compiler'].split()[0]}"
            svg = folder / f"chart-{system.lower()}-{theme}.svg"
            svg.write_text(draw(title, runs, colors), encoding="utf-8")
            # GitHub's phone app shows no SVG images, so the README uses PNG
            subprocess.run(["rsvg-convert", "--zoom=2", f"--background-color={BACKGROUND[theme]}", "-o", svg.with_suffix(".png"), svg], check=True)


if __name__ == "__main__":
    main()
