# ADR-004: Ninja runs in the toolchain environment; toolchain changes clean the config

- **Status:** accepted
- **Date:** 2026-12-12
- **Supersedes:** the env-block mechanism of Doc 5 §5.13 (row "Action identity" / "Tool binary change")

## Context

MSVC tools need the environment `vcvarsall.bat` creates (`INCLUDE`, `LIB`, `PATH`...).
Doc 5 §5.13 proposed running every action as `ninja -t msvc -e out/env/<hash>.env -- cl ...`,
so that the environment file's hash is part of each command line and Ninja's command hash
notices a toolchain change.

That doubles the number of processes per action (`ninja.exe` + `cl.exe`). Process creation
is one of the costs Windhover is trying to remove on Windows (Doc 18), and it applies to every
compile, every build.

## Decision

1. Windhover starts Ninja itself with the captured, filtered toolchain environment. Every
   compile and link inherits it; no wrapper process per action.
2. Tool paths in commands are absolute (`...\MSVC\14.44.35207\bin\Hostx64\x64\cl.exe`), so a
   toolset upgrade changes command lines and Ninja rebuilds.
3. For changes that are invisible in command lines (a Windows SDK update, environment
   changes), the toolchain fingerprint stored in `graph.bin` is compared on every re-plan.
   If it differs, Windhover runs `ninja -t clean` for that config before regenerating, so
   every output is rebuilt.
4. Early cutoff on import libraries: DLL links run through
   `wind __preserve-mtime <implib> -- link.exe ...` with `restat = 1`. If the new import
   library equals the old one after zeroing the timestamps link.exe writes (archive member
   dates, import-object and COFF header `TimeDateStamp`), the old mtime is restored, and
   Ninja does not relink consumers. This adds one process per DLL link only.

## Alternatives considered

- **`ninja -t msvc -e` per action** (Doc 5): correct, but +1 process per action.
- **A harmless extra flag carrying the fingerprint** (`/D`): pollutes the preprocessor;
  rejected in Doc 5 already.

## Consequences

- A toolchain change costs a full rebuild of the config, which is what correctness needs
  anyway.
- `build.ninja` is only valid together with the environment Windhover starts Ninja with;
  running `ninja -f out/debug/build.ninja` by hand from a plain shell does not work on
  Windows (it does from a developer prompt).
