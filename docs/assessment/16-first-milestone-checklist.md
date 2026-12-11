# 16. First-Milestone Implementation Checklist (M1 Walking Skeleton)

**Goal:** `cmakeplus build` builds a real, small, multi-target MSVC project end to end (a static library, a DLL and an executable), in Debug and Release, through the vendored Ninja, with correct incremental rebuilds for source and header edits and a usable `compile_commands.json`.

**Explicitly out of M1:** vcpkg, caching, generated sources, `when` blocks, Linux, clang, PCH and unity, the native executor, the profiler.

## 16.0 Preconditions (from M0)

- [ ] Spike S2 passed (Doc 15), go decision recorded as an ADR
- [ ] Spike S1 numbers recorded; dependency format chosen (`deps = msvc` with `/showIncludes` vs a `/sourceDependencies` → depfile wrapper)
- [ ] Name CMake+ confirmed (CLI `cmakeplus`, manifest `cmakeplus.toml`); non-affiliation notice in README
- [ ] Plan Zero baseline measured on the owner's project (Doc 1 §1.7)

## 16.1 Repository and CI

- [ ] Layout per Doc 11 §11.1 (only the modules needed now: `diag`, `platform`, `fp`, `manifest`, `toolchain` + `msvc`, `model`, `graph`, `exec` (ninja), `export`, `cli`)
- [ ] `CMakeLists.txt` bootstrap build (B0), one static lib per module, include paths restricted to allowed dependencies
- [ ] `tools/layers.toml` + `tools/check_layering.py`, run in CI
- [ ] Vendored: toml++, BLAKE3, xxHash, Catch2, Ninja source (built as `ninja.exe` by B0)
- [ ] GitHub Actions: `windows-2022` build + unit tests + layering check
- [ ] `.clang-format`, a `.clang-tidy` subset, `/W4 /WX /permissive-` for CMake+ itself
- [ ] ADR template + ADR-001 (Ninja executor, D1), ADR-002 (`std::expected` error handling, D8), ADR-003 (`/Z7` default, D5)

## 16.2 `diag` and `platform`

- [ ] `diag::Error`, `SourceLoc`, and a rustc-style renderer with source snippets
- [ ] Logger with levels and categories, writing UTF-8 to the console through `WriteConsoleW` (with redirect detection)
- [ ] `platform`: `UniqueHandle`, `atomicWrite(path, bytes)` (temp + `MoveFileExW` with write-through), long-path-safe path conversion (`\\?\`), `JobObject` with `KILL_ON_JOB_CLOSE`, `spawn(ProcessSpec)` with the `CREATE_SUSPENDED` → assign → resume sequence and an inherited-handle allowlist
- [ ] Unit tests: atomic write under concurrent readers; Job Object kills a grandchild process

## 16.3 `fp`

- [ ] `Hasher` with canonical field encoding (tag + length + bytes)
- [ ] `hashFile` (BLAKE3)
- [ ] `PathId` interning; normalization (case-preserving, separator-normalized, `..` resolved without touching the filesystem)
- [ ] Unit tests with known-answer vectors; a path round-trip property test

## 16.4 `manifest` (subset)

- [ ] Parse `format`, `[project]` (`name`, `cxx_std`), `[configs.debug|release]` (`optimize`, `debug_info`, `runtime`, `defines`), `[defaults]` (`warnings`, `warnings_as_errors`), `[target.X]` (`type`: executable/static/shared; `sources`, `exclude`, `deps`, `public_deps`, `includes`, `defines`, `public`/`private` subtables, `output_name`, `subsystem`)
- [ ] Unknown key → E0101 with a "did you mean"; type errors E0102; enum errors E0103; E0201; E0501
- [ ] Glob expansion (`*`, `**`, `?`), sorted, case-insensitive matching on Windows, default excludes for editor temp files
- [ ] Conformance tests: 15 valid + 20 invalid manifests with golden diagnostics
- [ ] A fuzz harness compiled (running it nightly can start in M2)

## 16.5 `toolchain` + `msvc`

- [ ] vswhere invocation (`-products * -requires ...VC.Tools.x86.x64 -format json -utf8`), instance selection (newest stable, or a constraint)
- [ ] vcvarsall capture (x64 host, x64 target), diffed against a minimal environment, cached in `%LOCALAPPDATA%\cmakeplus\toolchains\<fp>.bin` and `.cmakeplus/`
- [ ] `ToolFingerprint` (binary hashes of `cl`, `c1xx.dll`, `c2.dll`, `link`, `lib`; version; SDK version; env hash) + cheap mtime re-validation
- [ ] `/showIncludes` prefix probe (needed if `deps = msvc` was chosen)
- [ ] Option mapping for: std, optimize, debug_info (`/Z7` only in M1), runtime, defines, includes (project vs external `/external:I`), warnings, conformance defaults (Doc 8 §8.3)
- [ ] Link mapping: exe/dll/lib, `/DEBUG:FULL`, `/INCREMENTAL` (Debug), `/OPT:REF,ICF` (Release), `/IMPLIB`, `/PDB`, response files (UTF-16LE + BOM), `/SUBSYSTEM`
- [ ] Golden argv tests per option permutation
- [ ] `cmakeplus doctor` v0: prints the selected VS, toolset, SDK, Defender real-time status (read-only query) and Dev Drive presence

## 16.6 `model`

- [ ] Targets, configs, effective `CompileOptions` and `LinkOptions` per (target, config)
- [ ] Public/private propagation (Doc 10 §10.4), including static-lib link-item propagation through private deps
- [ ] Deterministic ordering; a diamond test (no duplicates, stable order)
- [ ] DLL handling: an import-lib link item for consumers; a runtime DLL `Copy` action next to dependent executables

## 16.7 `graph`

- [ ] `Artifact` and `Action` SoA storage; `GraphBuilder`; output-uniqueness check
- [ ] Action kinds: `Compile`, `Archive`, `Link`, `Copy`, `Stamp`
- [ ] Object path scheme `out/<cfg>/<target>/<hash8>_<stem>.obj`
- [ ] Identity hash (Doc 5 §5.1)
- [ ] Tarjan cycle detection with a user-vocabulary report (E2001)
- [ ] `serialize`/`deserialize` of `graph.bin` + a header with the manifest-set hash and toolchain fp (the no-op fast path)
- [ ] Property tests: random DAG round trip; injected cycles are always reported

## 16.8 `exec` (NinjaExecutor)

- [ ] Emit `out/<cfg>/build.ninja`: rules per action kind; `deps = msvc` (or depfile); `rspfile`/`rspfile_content` for link and lib; the env block via `ninja -t msvc -e out/env/<hash>.env --` (the hash covers the env + tool fp, Doc 5 §5.13); a `link` pool with depth max(1, cores/4)
- [ ] Write `build.ninja` only if its bytes differ (keeps Ninja's own regeneration logic quiet)
- [ ] Run the vendored `ninja.exe` inside a Job Object; stream its output; propagate the exit code; Ctrl+C handling (Doc 5 §5.9: first press graceful, second press kills)
- [ ] Stale-output cleanup: `ninja -t cleandead` after regeneration
- [ ] Golden `build.ninja` tests for `examples/`

## 16.9 `export` and `cli`

- [ ] `compile_commands.json` per config (`out/<cfg>/compile_commands.json`) + a copy or symlink at the workspace root for the active config, written atomically
- [ ] `cmakeplus build [-c debug|release] [-j N] [--keep-going] [target...]`, `cmakeplus clean`, `cmakeplus doctor`, `cmakeplus graph --dot`
- [ ] The no-op fast path: hash manifests + stat globbed dirs + toolchain revalidation → if `graph.bin` matches, go straight to Ninja

## 16.10 Example and acceptance

- [ ] `examples/skeleton/`: `mathlib` (static), `render` (shared, exports through `__declspec(dllexport)` macros, public dep on `mathlib`), `app` (executable, depends on `render`), with a shared header in `mathlib/include` and a private header in `render/src`
- [ ] **A1:** clean Debug and Release builds succeed; `app.exe` runs and prints the expected output (an integration test)
- [ ] **A2:** a second build is a no-op (Ninja reports "no work to do"; 0 processes spawned besides ninja)
- [ ] **A3:** editing `mathlib/include/vec.h` rebuilds exactly the TUs that include it, relinks `render.dll`, and does **not** relink `app.exe` if `render.lib` (the import lib) is unchanged (restat). If restat on import libraries is not yet implemented in M1, record the over-build as a known item for M2.
- [ ] **A4:** changing a define in `cmakeplus.toml` rebuilds exactly the affected target's objects
- [ ] **A5:** no-op time ≤ 1.25× a hand-written equivalent CMake + Ninja project (S1 method, median of 10)
- [ ] **A6:** clangd in VS Code resolves includes and go-to-definition across all three targets using `compile_commands.json`
- [ ] **A7:** the owner's smallest real (vcpkg-free) project builds with CMake+
- [ ] **A8:** CI green, layering check green, no TODOs without an issue link in `src/`
- [ ] Tag `v0.0.1`; write the M1 retrospective (actual hours vs the 210 h estimate) and re-plan M2 if the deviation is > 30%
