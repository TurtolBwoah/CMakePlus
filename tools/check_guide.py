#!/usr/bin/env python3
"""Keeps the user guide (docs/guide/) in step with the code:

- every key of schemas/windhover-1.schema.json appears as `key` in a manifest*.md page;
- every command and option of `wind help all` appears in a commands*.md page, and
  every WINDHOVER_* variable of the help in environment.md;
- every TOML block in the guide that starts with `format = 1` is valid TOML and passes
  the JSON Schema (skipped without the jsonschema module), and every other TOML
  block is valid TOML;
- every script in the guide that starts with `project(` runs.

Usage: check_guide.py <windhover binary>. Exit 1 with a list of problems."""
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import tomllib

ROOT = pathlib.Path(__file__).resolve().parent.parent
GUIDE = ROOT / "docs" / "guide"


def schema_keys(node, out):
    if isinstance(node, dict):
        for k, v in node.get("properties", {}).items():
            out.add(k)
            schema_keys(v, out)
        for k, v in node.items():
            if k != "properties":
                schema_keys(v, out)
    elif isinstance(node, list):
        for v in node:
            schema_keys(v, out)
    return out


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    problems = []
    schema = json.loads((ROOT / "schemas" / "windhover-1.schema.json").read_text(encoding="utf-8"))
    manifest_md = "\n".join(p.read_text(encoding="utf-8") for p in sorted(GUIDE.glob("manifest*.md")))
    for key in sorted(schema_keys(schema, set())):
        if f"`{key}`" not in manifest_md and f"[{key}]" not in manifest_md and f"[{key}." not in manifest_md and f".{key}]" not in manifest_md:
            problems.append(f"no manifest*.md page mentions the manifest key '{key}'")

    help_text = subprocess.run([sys.argv[1], "help", "all"], capture_output=True, text=True, check=True).stdout
    commands_md = "\n".join(p.read_text(encoding="utf-8") for p in [*sorted(GUIDE.glob("commands*.md")), GUIDE / "environment.md"])
    section = None
    for line in help_text.splitlines():
        if line.endswith(":") and not line.startswith(" "):
            section = line[:-1]
            continue
        if section == "commands":
            m = re.match(r"^  ([a-z]+(?: [a-z]+)?)\b", line)
            if m:
                command = m.group(1).split()[0]
                if f"## `{command}" not in commands_md:
                    problems.append(f"no commands*.md page has a section for '{command}'")
        if section in ("commands", "global options"):
            for opt in re.findall(r"(?<![\w-])(--[a-z][a-z-]*|-[a-zA-Z])\b", line):
                if opt not in commands_md:
                    problems.append(f"no commands*.md page mentions the option '{opt}' ({line.strip()})")
        if section == "environment":
            for var in re.findall(r"\b(WINDHOVER_[A-Z_]+)", line):
                if f"`{var}`" not in commands_md:
                    problems.append(f"environment.md does not mention {var}")

    try:
        import jsonschema
        validator = jsonschema.Draft7Validator(schema)
    except ImportError:
        validator = None
        print("jsonschema not installed; manifests in the guide are only parsed")
    blocks = 0
    for page in sorted(GUIDE.glob("*.md")):
        text = page.read_text(encoding="utf-8")
        for m in re.finditer(r"```toml\n(.*?)```", text, re.S):
            blocks += 1
            line = text[: m.start()].count("\n") + 2
            where = f"{page.relative_to(ROOT)}:{line}"
            try:
                doc = tomllib.loads(m.group(1))
            except tomllib.TOMLDecodeError as e:
                problems.append(f"{where}: not valid TOML: {e}")
                continue
            if validator and m.group(1).lstrip().startswith("format = 1"):
                for err in validator.iter_errors(doc):
                    problems.append(f"{where}: {'/'.join(map(str, err.path))}: {err.message}")
        for m in re.finditer(r"```text\n(project\(.*?)```", text, re.S):
            with tempfile.TemporaryDirectory() as folder:
                pathlib.Path(folder, "windhover.build").write_text(m.group(1), encoding="utf-8")
                r = subprocess.run([sys.argv[1], "-C", folder, "show"], capture_output=True, text=True, encoding="utf-8")
                if r.returncode != 0:
                    problems.append(f"{page.relative_to(ROOT)}: a script does not run:\n{r.stderr}")
    for p in problems:
        print(p)
    if problems:
        return 1
    print(f"guide ok: {blocks} TOML blocks checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
