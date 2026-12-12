#!/usr/bin/env python3
"""schemas/cmakeplus-1.schema.json (Doc 10 §10.1) stays in step with the parser:

- every valid conformance manifest (and the repository's own manifests) passes it;
- invalid cases whose errors are all schema-level (E0101 unknown key, E0102
  wrong type, E0103 bad value) fail it;
- the keys the parser accepts (its kKeys lists) are exactly the keys the
  schema names.
Exit code 77 (skipped) without the jsonschema module."""
import glob
import json
import os
import re
import sys
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))

try:
    import jsonschema
except ImportError:
    print("jsonschema not installed; skipping")
    sys.exit(77)

SCHEMA_LEVEL = {"E0101", "E0102", "E0103"}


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


def parser_keys():
    with open(os.path.join(ROOT, "src", "manifest", "manifest.cpp"), encoding="utf-8") as f:
        src = f.read()
    keys = set()
    for m in re.finditer(r"static const std::vector<std::string> k\w*Keys\{(.*?)\};", src, re.S):
        keys.update(re.findall(r'"([a-z0-9_]+)"', m.group(1)))
    return keys


def main():
    with open(os.path.join(ROOT, "schemas", "cmakeplus-1.schema.json"), encoding="utf-8") as f:
        schema = json.load(f)
    jsonschema.Draft7Validator.check_schema(schema)
    v = jsonschema.Draft7Validator(schema)
    failures = []

    valid = sorted(glob.glob(os.path.join(HERE, "format-1", "valid", "*.toml")))
    valid += [os.path.join(ROOT, "cmakeplus.toml")]
    valid += sorted(glob.glob(os.path.join(ROOT, "examples", "**", "cmakeplus.toml"), recursive=True))
    for path in valid:
        with open(path, "rb") as f:
            doc = tomllib.load(f)
        errs = sorted(v.iter_errors(doc), key=lambda e: list(e.path))
        if errs:
            failures.append(f"{os.path.relpath(path, ROOT)} should pass the schema:\n" +
                            "\n".join(f"  {'/'.join(map(str, e.path))}: {e.message}" for e in errs[:5]))

    checked = 0
    for path in sorted(glob.glob(os.path.join(HERE, "format-1", "invalid", "*.toml"))):
        with open(path[:-5] + ".expected", encoding="utf-8") as f:
            codes = set(re.findall(r"^error\[(E\d{4})\]", f.read(), re.M))
        if not codes or not codes <= SCHEMA_LEVEL:
            continue
        try:
            with open(path, "rb") as f:
                doc = tomllib.load(f)
        except tomllib.TOMLDecodeError:
            continue
        checked += 1
        if v.is_valid(doc):
            failures.append(f"{os.path.relpath(path, ROOT)} ({', '.join(sorted(codes))}) should fail the schema")

    missing = parser_keys() - schema_keys(schema, set())
    extra = schema_keys(schema, set()) - parser_keys()
    if missing:
        failures.append(f"keys the parser accepts but the schema lacks: {sorted(missing)}")
    if extra:
        failures.append(f"keys the schema names but the parser rejects: {sorted(extra)}")

    if failures:
        print("\n".join(failures))
        return 1
    print(f"schema: {len(valid)} valid manifests pass, {checked} schema-level invalid cases fail, keys match")
    return 0


if __name__ == "__main__":
    sys.exit(main())
