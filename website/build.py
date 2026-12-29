#!/usr/bin/env python3
"""Builds the whole website into site/: the pages of website/pages/, the docs (MkDocs, in site/docs/), and
redirects from the addresses that the docs had before. Then checks every internal link.

Usage: pip install -r requirements-docs.txt && python website/build.py
Look at it with: python -m http.server -d site"""
import html
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import urllib.parse

import jinja2
import markupsafe
import pygments
import pygments.formatters
import pygments.lexers

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
SITE = ROOT / "site"
SITE_URL = os.environ.get("SITE_URL", "https://turtolbwoah.github.io/Windhover").rstrip("/") + "/"
REPO_URL = "https://github.com/" + os.environ.get("GITHUB_REPOSITORY", "TurtolBwoah/Windhover")


def code(text, language):
    formatter = pygments.formatters.HtmlFormatter(cssclass="code")
    return markupsafe.Markup(pygments.highlight(text.strip("\n"), pygments.lexers.get_lexer_by_name(language), formatter))


def icon(name):
    body = json.loads((HERE / "icons.json").read_text(encoding="utf-8"))[name]
    return markupsafe.Markup(f'<svg class="icon" viewBox="0 0 24 24" aria-hidden="true">{body}</svg>')


def results():
    """The last results when this was built; bench.js then fetches newer ones. Runs from before the rename say Kestrel."""
    return json.loads((HERE / "results.json").read_text(encoding="utf-8").replace('"Kestrel', '"Windhover'))


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def version():
    """The version of the source this site is built from."""
    return re.search(r"project\(windhover VERSION ([\d.]+)", (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))[1]


def pages():
    env = jinja2.Environment(loader=jinja2.FileSystemLoader([HERE / "pages", HERE / "docs-theme"]), autoescape=True,
                             undefined=jinja2.StrictUndefined, trim_blocks=True, lstrip_blocks=True)
    env.filters["code"] = code
    env.globals["icon"] = icon
    for source in sorted((HERE / "pages").glob("[!_]*.html")):
        name = source.stem
        folder = "" if name in ("index", "404") else name + "/"
        # GitHub shows 404.html at any depth, so its links must start at the top.
        root = urllib.parse.urlsplit(SITE_URL).path if name == "404" else "../" if folder else "./"
        text = env.get_template(source.name).render(page=name, root=root, site=SITE_URL, url=SITE_URL + folder, repo=REPO_URL, results=results(), version=version())
        write(SITE / (name + ".html" if name == "404" else folder + "index.html"), text)


def redirects():
    for page in (SITE / "docs" / "guide").rglob("index.html"):
        old = page.relative_to(SITE / "docs")
        target = "../" * (len(old.parts) - 1) + "docs/" + old.parent.as_posix() + "/"
        write(SITE / old, f'<!DOCTYPE html><meta charset="utf-8"><title>Moved</title><link rel="canonical" href="{target}">'
                          f'<script>location.replace("{target}" + location.hash)</script>'
                          f'<meta http-equiv="refresh" content="0; url={target}"><a href="{target}">This page has moved</a>\n')


def broken_links():
    ids = {}
    problems = []
    files = [p for p in SITE.rglob("*.html") if p != SITE / "docs" / "404.html"]
    texts = {p: p.read_text(encoding="utf-8") for p in files}
    for p, text in texts.items():
        ids[p] = set(re.findall(r'\bid="?([^"\s>]+)', text))
    base = urllib.parse.urlsplit(SITE_URL).path
    for p, text in texts.items():
        for link in re.findall(r'<(?:a|link|script|img)\b[^>]*?\b(?:href|src)="?([^"\s>]+)', text):
            url = urllib.parse.urlsplit(html.unescape(link))
            if url.scheme or url.netloc:
                continue
            path = urllib.parse.unquote(url.path)
            target = (SITE / path[len(base):] if path.startswith(base) else p.parent / path if path else p).resolve()
            if target.is_dir():
                target /= "index.html"
            if not target.is_file():
                problems.append(f"{p.relative_to(SITE)}: {link} does not exist")
            elif url.fragment and target in ids and urllib.parse.unquote(url.fragment) not in ids[target]:
                problems.append(f"{p.relative_to(SITE)}: {link} has no such section")
    return problems


def main():
    shutil.rmtree(SITE, ignore_errors=True)
    subprocess.run([sys.executable, "-m", "mkdocs", "build", "--strict", "--quiet", "-f", ROOT / "mkdocs.yml"], check=True,
                   env={**os.environ, "DOCS_URL": SITE_URL + "docs/", "REPO_URL": REPO_URL})
    shutil.copytree(HERE / "static", SITE / "static")
    for script in ("install.sh", "install.ps1"):
        shutil.copy(ROOT / script, SITE)
    write(SITE / "static" / "results.json", json.dumps(results()))
    pages()
    redirects()
    problems = broken_links()
    print("\n".join(problems) or f"site ok: {sum(1 for _ in SITE.rglob('*.html'))} pages")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
