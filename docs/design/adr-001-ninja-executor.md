# ADR-001: Ninja is the executor through v1.0

- **Status:** accepted
- **Date:** 2026-12-12
- **Decision tag:** D1

## Context

Windhover owns the build graph (identity, cycle checks, serialization), but something has to
run the actions: schedule processes, track header dependencies, decide what is out of date
and survive crashes. Writing that executor is a large, correctness-critical piece of work
(Doc 5).

## Decision

The v1 executor is `NinjaExecutor`: Windhover writes `out/<config>/build.ninja` from its graph
and runs a vendored, pinned Ninja (1.12.1, `third_party/ninja`, shipped next to
`windhover.exe`). Ninja tracks headers through `deps = msvc` (`/showIncludes`) or
`deps = gcc` (depfiles), and its `.ninja_log` / `.ninja_deps` provide crash consistency.

## Alternatives considered

- **Native executor now.** Better guarantees (content-based restat, memory-aware
  scheduling), but months of work before anything builds. Deferred to gate G1 (Doc 12),
  decided on measured overhead.
- **System Ninja.** Version drift changes behavior (dyndep, restat details); pinning is
  cheap.

## Consequences

- Header up-to-date checks are mtime-based (weaker than content hashes, Doc 5 §5.13).
- Early cutoff needs explicit `restat` plus a wrapper for import libraries (ADR-004).
- Gate G1 revisits this with benchmark data.
