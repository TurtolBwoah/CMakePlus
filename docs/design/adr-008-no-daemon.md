# ADR-008: No daemon in v1

- **Status:** accepted
- **Date:** 2026-12-12
- **Decision tag:** D2

## Context

Bazel, Buck2 and Gradle keep a server process alive between builds so that the next build
starts from a loaded graph. Doc 2 (assumption 3) rejects this for v1: CMake+ has no
expensive rule-analysis phase, because the manifest is declarative and loading the cached
graph is a single read of `graph.bin`. A daemon
adds staleness risk: `ReadDirectoryChangesW` drops events on buffer overflow, has trouble with
network shares and junctions, and sees nothing that changed while the daemon was down. It also adds lifecycle bugs, such as orphaned
processes and version skew between the CLI and the server.

## Decision

Every `cmakeplus` invocation is a fresh process. Speed comes from persistent files
instead: `graph.bin` with an inputs key (Doc 3 §3.5), the input pre-pass that stats only
recorded files (Doc 6 §6.4), the toolchain capture cache, the probe cache and the action
cache.

## Alternatives considered

- **A daemon with file watching.** The gain is tens of milliseconds at this scale, and
  the risk is stale builds, which the project treats as the worst failure (Doc 6).
- **An optional daemon.** That would mean two code paths to keep correct and to test
  with the oracle.

## Consequences

- No-op builds pay for process start plus a stat of the recorded inputs. The benchmark
  harness measures this (`bench/`, Doc 13). The benchmark work removed a double read of
  `.ninja_deps` and an fsync per build.
- Revisit when: no-op time on the benchmark corpus exceeds the Doc 18 §18.5 goal and the
  profile shows the time is in loading state, not in stat calls.
