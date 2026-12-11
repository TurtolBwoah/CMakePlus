# 3. Technical Architecture

## 3.1 Architectural stance

- **Three phases, each cached by content:** *resolve* (manifests, toolchains, packages), then *plan* (project model and build graph), then *execute* (an executor backend runs the actions). A no-op build skips resolve and plan entirely after one hash check, and runs only the executor's dependency check.
- **The graph is ours, the executor is pluggable.** `NinjaExecutor` (emits `build.ninja` + dyndep files and runs a vendored `ninja.exe`) is the v1 backend. `NativeExecutor` (in-process scheduler, Doc 5) is designed now and built only if gate G1 passes (Doc 12). The engine design in Doc 5 is written for the native executor. §5.12 maps each feature to its Ninja equivalent.
- **The in-process scheduler exists in v1 regardless.** It runs *resolve-phase* work: toolchain probes, vcpkg invocations, package probes and module scans in configure. This keeps the scheduler code exercised before gate G1.
- **No daemon** (Doc 2, assumption 3).

## 3.2 Module list: changes from the proposed 21

| Proposed | Final module | Change and justification |
|---|---|---|
| 1 CLI | `cli` | Unchanged |
| 2 Configuration parser | `manifest` | Renamed: it parses *and validates* the manifest into a typed AST with source locations |
| 3 Project model | `model` | **Absorbs 5 "Dependency resolver"**: usage-requirement propagation (public/private/interface) is a project-model computation, not a separate subsystem |
| 4 Build graph engine | `graph` | Unchanged; owns node and edge identity, dyndep and cycle detection |
| 5 Dependency resolver | → `model` | Merged (see above). Package *version* resolution belongs to vcpkg, not us. |
| 6 Scheduler | `sched` | Unchanged; used by resolve phase in v1 and by `NativeExecutor` later |
| — | `exec` | **New:** executor backends (`NinjaExecutor`, `NativeExecutor`), process spawning, Job Objects, output capture |
| 7 Compiler abstraction, 11 Linker abstraction | `toolchain` | **Merged into one module with two interfaces.** Both share discovery, environment capture and fingerprinting, and the MSVC backend implements both against one discovered installation. |
| 8–10 GCC/Clang/MSVC backends | `toolchain/msvc`, `toolchain/clang`, `toolchain/gcc` | Sub-modules |
| 12 Incremental build engine | `state` | Renamed: persistent build state (the log, dependency records, output signatures) plus the rebuild decision |
| 13 Fingerprinting | `fp` | Unchanged; pure hashing and path normalization services |
| 14 Local cache, 15 Remote cache | `cache`, `cache/reapi` | Remote is a storage backend behind the same interface |
| 16 Package manager integration, 17 vcpkg | `pkg`, `pkg/vcpkg` | `pkg` defines `PackageProvider` and the CPS/probe/pkg-config readers. `vcpkg` implements the provider. |
| 18 Platform abstraction | `platform` | Unchanged |
| 19 Diagnostics and logging | `diag` | Unchanged |
| 20 Profiler | `profile` | Unchanged |
| 21 Testing framework | `testrun` | Interpreted as *running the user's tests* (CTest equivalent). The internal test infrastructure is in Doc 11. |
| — | `export` | **New:** `compile_commands.json`, VS Code/CLion/VS Open-Folder files, Chrome trace. It is separate so that IDE churn never touches the engine. |

## 3.3 Module dependency graph

Arrows point from a module to the modules it may depend on. CI enforces the layering (Doc 11 §11.3).

```mermaid
graph TD
  cli --> export
  cli --> testrun
  cli --> profile
  cli --> exec
  cli --> pkgv[pkg/vcpkg]

  export --> graph
  export --> model
  testrun --> exec
  profile --> diag

  exec --> sched
  exec --> state
  exec --> cache
  exec --> graph
  exec --> platform

  sched --> graph
  sched --> diag

  state --> fp
  state --> graph
  cache --> fp
  cache --> reapi[cache/reapi]
  reapi --> platform

  graph --> model
  graph --> toolchain
  graph --> fp

  model --> manifest
  model --> pkg
  model --> toolchain

  pkgv --> pkg
  pkgv --> sched
  pkgv --> toolchain
  pkg --> fp
  pkg --> platform

  toolchain --> msvc[toolchain/msvc]
  toolchain --> clang[toolchain/clang]
  toolchain --> gcc[toolchain/gcc]
  msvc --> platform
  clang --> platform
  gcc --> platform
  toolchain --> fp

  manifest --> diag
  fp --> platform
  platform --> diag
```

Layers, from lowest to highest:

| Layer | Modules | May depend on |
|---|---|---|
| L0 | `diag` | std only (plus fmt if `std::format` is insufficient) |
| L1 | `platform` | L0 |
| L2 | `fp` | L0–L1 |
| L3 | `manifest`, `toolchain` (+ backends) | L0–L2 |
| L4 | `pkg`, `model` | L0–L3 (`model` → `pkg` allowed; `pkg` → `model` forbidden) |
| L5 | `graph` | L0–L4 |
| L6 | `state`, `cache` (+ `reapi`), `sched` | L0–L5 |
| L7 | `exec`, `pkg/vcpkg` (needs `sched` for parallel probes) | L0–L6 |
| L8 | `export`, `testrun`, `profile` | L0–L7 |
| L9 | `cli` | anything |

## 3.4 End-to-end build lifecycle

```mermaid
flowchart TD
  start([cmakeplus build -c debug]) --> h0{manifest-set hash +<br/>toolchain fp + pkg lock<br/>== graph.bin header?}
  h0 -- yes --> ex
  h0 -- no --> r1[Parse + validate manifests]
  r1 --> r2[Resolve toolchain<br/>vswhere / env capture<br/>cached by fp]
  r2 --> r3[Resolve packages<br/>vcpkg install if lock changed<br/>CPS / probe, cached by ABI hash]
  r3 --> p1[Build project model<br/>propagate usage requirements]
  p1 --> p2[Build graph<br/>nodes, edges, action keys]
  p2 --> p3[Cycle check + validation]
  p3 --> p4[Persist graph.bin atomically]
  p4 --> p5[Emit build.ninja + env blocks<br/>only if content changed]
  p5 --> ex[Execute<br/>NinjaExecutor or NativeExecutor]
  ex --> c1{per action:<br/>up to date?}
  c1 -- yes --> skip[skip]
  c1 -- no --> c2{cache hit?}
  c2 -- yes --> rest[restore outputs atomically]
  c2 -- no --> run[spawn in Job Object<br/>capture deps + output]
  run --> st[store to cache if cacheable]
  rest --> rec
  st --> rec[record in build log]
  skip --> done
  rec --> done{all done?}
  done -- yes --> fin[Flush state, write trace,<br/>update compile_commands.json]
  fin --> stop([exit code])
```

## 3.5 Persistent files

| Path | Owner | Content | Consistency |
|---|---|---|---|
| `cmakeplus.toml` (and members) | User | Manifest | — |
| `cmakeplus.lock` | Tool, committed | Resolved toolchain constraints and vcpkg baseline; package ABI hashes for information | Rewritten atomically |
| `vcpkg.json` | Generated from `cmakeplus.toml`, or user-owned (Doc 9 §9.3) | vcpkg manifest | — |
| `.cmakeplus/graph.bin` | Tool | Serialized graph + header hashes | Write-temp-then-rename |
| `.cmakeplus/state/log` | Tool | Append-only build log (Doc 5 §5.11) | Append + periodic compaction |
| `.cmakeplus/toolchains/<fp>.bin` | Tool | Captured environment, versions, capabilities | Immutable once written |
| `.cmakeplus/pkgs/<abi>.json` | Tool | Resolved package usage per config | Immutable |
| `out/<cfg>/build.ninja` | Tool | Ninja file (v1 executor) | Rewritten only if bytes differ |
| `%LOCALAPPDATA%\cmakeplus\cache` | Tool, shared across projects | CAS + action cache (Doc 7) | Content-addressed |
