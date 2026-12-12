# ADR-003: `/Z7` (debug info in objects) is the default

- **Status:** accepted
- **Date:** 2026-12-12
- **Decision tag:** D5

## Context

`/Zi` makes every compile of a target write to one shared PDB through `mspdbsrv`, which
serializes compiles, needs `/FS` under parallel builds, and makes objects uncacheable
because the debug info lives outside them.

## Decision

`debug_info = "embedded"` maps to `/Z7` and is the default for every config. The linker
still produces a full PDB per executable or DLL (`/DEBUG:FULL /PDB:bin/<name>.pdb`).
`debug_info = "separate"` (`/Zi` with a per-object PDB) and `"edit-and-continue"` (`/ZI`)
are part of the format but return E0004 until they are implemented.

## Consequences

- Objects are self-contained and cacheable (M3/M5).
- Objects are larger; link time can grow slightly for very large projects. Benchmarks
  (Doc 13) will tell whether `/DEBUG:FASTLINK` or lld-link should become the Debug default.
