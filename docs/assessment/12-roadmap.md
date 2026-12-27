# 12. Development Roadmap

## 12.1 Changes to the proposed phase order

| Proposed order | Problem | Revised |
|---|---|---|
| 1 Foundation and CLI | A CLI with no build behind it proves nothing | Folded into M1 (walking skeleton) |
| 2 Config, 3 Graph, 4 Compiler, 5 Scheduler | Sequential horizontal layers; nothing usable until phase 5 | **M1 is a vertical slice:** a manifest subset + MSVC + graph + Ninja executor, building a real multi-target project |
| 5 Parallel scheduler | Ninja provides it (D1) | Native scheduler only for the resolve phase (M2) and behind gate G1 |
| 6 Incremental builds after 4–5 | Correctness must be designed in from the first graph | Incremental correctness + the oracle in **M2** |
| 7 Caching before 8 vcpkg | vcpkg is the top risk and the main user value; caching is "nice" | **vcpkg in M2**; caching M3 (sccache) / M5 (own) |
| 8 vcpkg late | Late discovery of the top risk | **Spike S2 in M0**, before any product code |
| 9 Windows, Linux, macOS together | Splits a 1-person effort three ways | Windows through v0.3; Linux in M4; macOS after 1.0 |
| 10 Performance optimization | Performance is a property of the design | Benchmarks from M1; optimization only against measured gaps |
| 11 Testing and stability late | Testing is not a phase | Tests, fuzzing and the oracle from M1–M2 |

## 12.2 Effort assumptions

- **Base case:** 1 developer, about 15 h/week ≈ 650 h/year. Estimates below are focused engineering hours **plus 30% contingency** (already included). Total to v1.0 ≈ **1,900 h ≈ 29–33 months**, including the speed work from Doc 18.
- **3-FTE case:** about 105 h/week across the team. The same scope takes about 4–5 months. With the extended scope (native executor if G1 passes, macOS, modules, `.sln` generation, Conan), it takes about 10–12 months.
- Difficulty scale: S < 40 h, M 40–120 h, L 120–300 h, XL > 300 h.

## 12.3 Milestones

### M0: Plan Zero and de-risking spikes (pre-code)

- **Tasks:** Plan Zero tuned CMake baseline on the owner's project (Doc 1 §1.7). Spikes S1 (Windows/Ninja overhead), S2 (package probe on the top-50 ports), S4 (vcpkg triplet/ABI stability), S6 (MSVC determinism and path mapping) — Doc 15. Send the trademark question to Kitware (Doc 2, assumption 8).
- **Prerequisites:** none.
- **Deliverables:** spike reports with numbers (in `docs/design/`); the baseline benchmark result; a name.
- **Acceptance:** S2 ≥ 45/50 ports resolve and link and run in Debug and Release (go condition 1, Doc 1 §1.6). S1 numbers recorded for Ninja no-op, stat cost, spawn cost, `/sourceDependencies` parse cost.
- **Tests:** spike scripts committed.
- **Risks:** S2 fails → stop or rescope (Doc 1 §1.6).
- **Difficulty / effort:** M / **80 h** (3 FTE: 1 week).

### M1: Walking skeleton (v0.0.x)

A vertical slice. The detailed checklist is Doc 16.

- **Tasks:** `manifest` subset (`project`, `target` with `type`, `sources`, `includes`, `defines`, `deps`, `configs.debug/release`). MSVC discovery (vswhere + cached vcvars capture). `model` with public/private propagation. `graph` (Compile, Archive, Link, Stamp). `NinjaExecutor` emitting `build.ninja` with `/showIncludes` deps and response files. `compile_commands.json`. `cmakeplus build`, `cmakeplus clean`. B0 CMake build of CMake+. CI on Windows.
- **Prerequisites:** M0 passed.
- **Deliverables:** `cmakeplus build` builds a 3-target project (static lib + DLL + exe) in Debug and Release, and the owner's smallest real project.
- **Acceptance:** (1) clean and incremental builds succeed and the executables run; (2) no-op ≤ 1.25× hand-written CMake + Ninja (S1 method); (3) `compile_commands.json` works with clangd in VS Code; (4) CI is green.
- **Tests:** unit (manifest, model, graph), golden `build.ninja`, integration on `examples/`.
- **Risks:** vcvars capture fragility (R5); scope creep into the config format.
- **Difficulty / effort:** L / **210 h** (3 FTE: 2–3 weeks).

### M2: v0.1 MVP: correct incremental builds and vcpkg

**v0.1 MVP definition.** A user with an MSVC project that uses vcpkg can write a `cmakeplus.toml` with targets, configs, usage requirements, conditionals, generated headers and vcpkg dependencies. They get correct incremental Debug and Release builds, tests run with `cmakeplus test`, and IDE support comes through `compile_commands.json`. No cache, no Linux, no modules.

- **Tasks:** the full format-1 manifest (`when`, `generate`, workspace, tests). Generated headers with order-only edges (Doc 5 §5.4). `/sourceDependencies` → depfile wrapper (if S1 favors it). The Doc 6 §6.4 pre-pass for older-mtime replacement. Shadowing-header detection (Doc 6 §6.5.1). Stale-output cleanup. vcpkg provider: triplet derivation, install phase, CPS reader, CMake probe, compat checks (Doc 9). Runtime DLL copy actions. `cmakeplus test`. `cmakeplus doctor`. The rebuild oracle (PR + nightly). Fuzzing for manifest and depfile parsers. The resolve-phase `sched` with Job Objects.
- **Prerequisites:** M1.
- **Deliverables:** v0.1 release (zip + winget/scoop manifest later); user docs for the manifest.
- **Acceptance:** (1) the oracle shows zero divergences over 1,000 nightly random sequences; (2) the top-50 ports corpus is green; (3) the owner's main project builds daily on CMake+; (4) warm-cache configure (scenario H) ≤ 2 s for the reference project [target, Hypothesis]; (5) every validation error in Doc 10 §10.5 has a conformance test.
- **Risks:** R1 (package resolution), R2 (stale builds), R7 (owner time).
- **Difficulty / effort:** XL / **430 h** (3 FTE: 5–6 weeks).

### M3: v0.2: self-hosting, cache v0, diagnostics

- **Tasks:** self-hosting (B2). Cache via an **sccache launcher** (`[cache] backend = "sccache"`, `/Z7` enforced). `cmakeplus explain <path>` (why rebuilt / why up to date). Profiler (Chrome trace, critical path report). `cmakeplus report`. Unity builds + PCH (Doc 8 §8.6–8.7). **Speed work (Doc 18 §18.7):** lld-link probe and Debug default, import-library and early-cutoff wrapper, adaptive unity + `check --unity`, PCH suggestions (`report --pch`, `pch --apply`), sccache shared-backend auto-config. **Gate G1 is decided here** (moved from M4), on the all-hit benchmark.
- **Prerequisites:** M2.
- **Deliverables:** v0.2; self-hosting CI job.
- **Acceptance:** stage-2/stage-3 identical; the all-hit clean build with sccache is within 1.1× of CMake + Ninja + sccache; the profiler trace opens in Perfetto; PCH/unity pass the oracle.
- **Difficulty / effort:** L / **420 h** (250 h + 170 h speed work).

### M4: v0.3: Linux and clang (or the native executor, if G1 passed)

- **Tasks:** clang-cl backend on Windows. GCC and Clang backends on Linux (POSIX `platform`). Linux vcpkg triplets (`x64-linux`). Linux CI. Benchmarks on both OSes. If gate G1 passed in M3: build `NativeExecutor` (+~300 h, which pushes Linux to M5).
- **Prerequisites:** M3.
- **Acceptance:** examples + the oracle pass on Linux (GCC, Clang) and with clang-cl on Windows; G1 decision written as an ADR.
- **Difficulty / effort:** L / **250 h**.

**Gate G1 (native executor), decided with data:** build `NativeExecutor` only if at least one holds on the benchmark corpus: (a) wrapper/spawn overhead > 10% of all-hit clean-build time *after* CMake+'s own cache is designed; (b) mtime-semantics bugs found in the field that the pre-pass cannot fix cheaply; (c) memory-related slowdowns > 15% in LTCG builds that static pools cannot fix. Otherwise, defer past 1.0.

### M5: v0.5: own action cache, remote read, IDE integration

- **Tasks:** `cache` (local CAS + AC, two-level keys, verification, GC: Doc 7). Link and archive caching. A REAPI HTTP client (read-only default, CI write). Portable mode with path mapping (if S6 says it is reliable). Visual Studio Open-Folder files (`launch.vs.json`, `tasks.vs.json`) so F5 debugging works. `cmakeplus import cmake` (Doc 10 §10.12).
- **Prerequisites:** M3 (M4 in parallel in the 3-FTE case).
- **Acceptance:** the oracle with the cache on passes; the poisoning suite passes; the sampling verifier runs at 1% without mismatches over 30 days of the owner's use; F5 in VS launches and debugs the selected target.
- **Difficulty / effort:** XL / **370 h** (includes 40 h for the opt-in stdlib PCH, Doc 18 L6).

### M6: v0.9 beta → v1.0

- **Tasks:** hardening (fuzz-found bugs, error message review), documentation (user guide, migration guide), published benchmarks (Doc 13), installer (zip + winget + scoop), format-1 freeze, ADR cleanup, support for the 2 most recent VS major versions.
- **Acceptance (v1.0):** 3 external projects (not the owner's) build daily for 1 month with no stale-build reports; zero open P1 correctness bugs; benchmark goals (Doc 13 §13.7) met or explained; the format-1 schema frozen.
- **Difficulty / effort:** L / **150 h**.

**Total (base case):** 80 + 210 + 430 + 420 + 250 + 370 + 150 = **1,910 h ≈ 1,900 h** (plus 80 h for `import std` if it makes 1.0).

## 12.4 Timeline (base case, ~15 h/week)

```mermaid
gantt
  dateFormat  YYYY-MM
  axisFormat  %Y-%m
  section Pre
  M0 Plan Zero + spikes      :m0, 2027-01, 2M
  section Product
  M1 Walking skeleton        :m1, after m0, 4M
  M2 v0.1 MVP                :m2, after m1, 7M
  M3 v0.2 self-host + cache0 + speed :m3, after m2, 7M
  M4 v0.3 Linux + clang + G1 :m4, after m3, 4M
  M5 v0.5 cache + remote + IDE :m5, after m4, 5M
  M6 v0.9 → v1.0             :m6, after m5, 3M
```

(Start date illustrative.) About 32 months under the base case.

## 12.5 Cut list: deliberately deferred until after 1.0

| Feature | Why deferred |
|---|---|
| Native executor | Gate G1; Ninja suffices (Doc 1) |
| Persistent daemon / file watcher | Doc 2, assumption 3 |
| USN-journal stat acceleration | Optimization with correctness risk; no measured need |
| C++20 named modules support (build, BMIs) | **Pulled forward and built, see `docs/design/m1-notes.md`.** The original plan: the graph is designed for it (Doc 5 §5.3); shipping waits for user demand and tool maturity. *In the 3-FTE case: pull into v1.0 for MSVC + Clang.* |
| Header units | Toolchain support is uneven |
| macOS, ARM64 host builds | Platform breadth vs 1 developer |
| Remote execution / distributed compilation | IncrediBuild, FASTBuild and sccache-dist exist |
| gRPC REAPI transport | HTTP is enough for cache use |
| Conan provider | vcpkg first |
| Visual Studio `.sln`/`.vcxproj` generation | The Open Folder path covers F5 in v1 |
| Native `*Targets.cmake` parsing | Doc 9 §9.6 |
| Overlap of vcpkg install with project compiles | Doc 9 §9.10 |
| File-access tracing for custom commands | Doc 5 §5.12 |
| `LNK2019` → "missing dependency" mapping, unity hygiene checker | Diagnostics polish |
| CUDA, ISPC, Fortran, C#, resource compilers other than `rc.exe` | Language breadth |
| Plugin or scripting API | **Scripting was added at the owner's request, see [ADR-010](../design/adr-010-build-scripts.md).** The original reason: contrary to the non-Turing-complete principle |
