# M1 implementation notes

Decisions and deviations made while implementing the walking skeleton (Doc 16), for the
M1 retrospective.

## Deviations from the plan

| Plan | What was done | Why |
|---|---|---|
| M0 gate: spikes S1, S4, S6 before product code (Doc 12) | M1 started with only S2 done | The owner asked for implementation to continue. S1 is still needed for acceptance item A5 (no-op ≤ 1.25× CMake + Ninja) and to choose between `/showIncludes` and `/sourceDependencies`; M1 uses `deps = msvc` (`/showIncludes`), which Doc 16 §16.0 allows. |
| Objects in `out/<cfg>/<target>/` (Doc 5 §5.1) | `out/<cfg>/obj/<target>/<hash8>_<stem>.obj`; executables and DLLs in `out/<cfg>/bin/`, static and import libraries in `out/<cfg>/lib/` | A shared `bin/` means project DLLs are already next to the executables that load them, so no runtime-DLL copy action is needed for project targets (vcpkg DLLs in M2 still need one). A target named `bin` or `lib` cannot collide with these directories because they are one level below the config. |
| Per-action env wrapper (Doc 5 §5.13) | Ninja runs in the toolchain environment | ADR-004 |
| Linux in M4 | A minimal GCC/Clang backend exists now | Windhover is developed partly on Linux; the backend lets the whole pipeline and the integration test run there. It is not a supported user platform yet. |
| Machine-global toolchain cache in `%LOCALAPPDATA%` (Doc 8 §8.1) | `.windhover/toolchains/` per project, plus a copy per user in the `toolchains` folder of the user cache (`~/.cache/windhover`, `%LOCALAPPDATA%\windhover`) that new projects start from | The probes cost 0.1 to 0.8 s per checkout with GCC and Clang, and `vcvarsall` seconds. A copy is used only while its files are unchanged and the same linkers are on `PATH`. A developer prompt is never shared, and `vswhere` still runs once per project to notice a newer Visual Studio. |
| Bootstrap B1 (`bootstrap.ps1`, Doc 11 §11.2) | Not yet | Not on the M1 checklist; B0 (CMake) is the bootstrap for now. |
| Fuzz harness for the manifest parser (Doc 16 §16.4) | Done in M2 | `tests/fuzz` (libFuzzer with Clang on Linux; see the notes on [M2](m2-notes.md) and [M6](m6-notes.md)). Not in CI yet. |

## Error codes added

The format's error table (Doc 10 §10.5) is extended with:

| Code | Meaning |
|---|---|
| E0004 | A key or value that is part of format 1 but not implemented in this version |
| E0005 | TOML syntax error |
| E0006 | No `windhover.toml` found |
| E0104 | Invalid project, target or config name |
| E0105 | `inherits` names an unknown config |
| E0106 | `inherits` cycle |
| E0107 | Unknown config requested on the command line |
| E0108 | A required key or table is missing |
| E0109 | `[target.X.test]` on a target whose type is not `test` |
| E0110 | A value has the wrong form (vcpkg baseline, dependency version, manual path, package reference) |
| E0204 | A target uses a package that is not in `[dependencies]` |
| E0502 | `[workspace]`, `[configs]`, `[toolchain]`, `[tools]`, `[dependencies]`, `[vcpkg]` or `[cache]` in a workspace member (they belong in the root) |
| E0702 | A `[dependencies]` version constraint without a `[vcpkg] baseline` |
| E0703 | A dependency `platform` cfg that cannot be written as a vcpkg platform expression |
| E0704 | Configs mix static and dynamic runtimes while using vcpkg dependencies (one triplet) |
| E0010 | `wind explain` was given a path that is not part of the build |
| E4002 | A Ninja query (`-n -d explain`, `-t deps`) failed |
| E0801 | The `[cache]` launcher program does not exist or the backend is not on PATH |
| E0503 | A literal workspace member directory has no `windhover.toml` |
| E0504 | A `default_members` entry is not a member |
| E0505 | A member path is absolute or leaves the workspace root |
| W0501 | A members pattern matched no directory with a manifest |
| E0603 | A `[tools]` program was not found on PATH |
| E0604 | Two generate steps of one target have the same name |
| E0605 | `host_tool = true` on a target that is not an executable |
| E0606 | A generator exited successfully but did not write a declared output (build time) |
| E0411 | `type` set inside a `[[when]]` block (a target's kind cannot depend on cfg) |
| E0311 | A `sources` pattern is absolute or leaves the project directory |
| E0312 | A matched source file has a type windhover cannot compile yet |
| E0314 | The `pch` header does not exist |
| E0422 | A target sets both `pch` and `pch_reuse_from` |
| E0423 | `pch_reuse_from` names the target itself or a target without `pch` |
| E0424 | `pch_reuse_from` between targets whose compile flags differ (the note lists what differs) |
| E0425 | A target sets `std_pch = true` together with `pch` or `pch_reuse_from` |
| E0426 | `import_std = true` with a C++ standard before C++23 |
| E0427 | Two sources of a target declare the same C++20 module |
| E0428 | A C++20 module, and a compiler without them (Xcode's Clang) |
| E3006 | `[cache] portable = true` with a toolchain that has no path mapping yet (MSVC, clang-cl) |
| W0302 | A `[cache]` remote with MSVC or clang-cl: keys stay absolute, so only checkouts at the same path share entries |
| E3005 | `import_std = true`, but the toolchain cannot build the std module (GCC or libstdc++ before 15, libc++ before 17, clang-cl before 20, no `std.ixx`) |
| E2002 | Two actions produce the same file (for example two targets with the same `output_name`) |
| E2101 | A compile read a generated file under `out/<cfg>/` that no step declares, or whose producer it is not ordered after (checked from the dependency log after the build) |
| E3001–E3004 | Toolchain discovery failures |
| E3100 | vcpkg not found (Doc 9 uses E3001, which toolchain discovery already had) |
| E3101 | `vcpkg install` failed |
| E3102, E3103 | User-owned `vcpkg.json` lacks a dependency, or is missing / not generated by windhover |
| E3110, E3111 | A named package target does not exist; no usage alternative resolved |
| E3112, E3113 | The CMake probe failed; cmake not found |
| E3114 | A package reference was not resolved (internal) |
| E3190 | Invalid JSON (vcpkg files, File API replies) |
| E3120 | A `.cps` file is malformed or a component cannot be resolved (the probe is used instead) |
| E3130, E3131 | `import cmake`: the folder is not a configured CMake build tree; the output file exists (pass --force) |
| E3200, W3200 | A dependency library is not a readable COFF archive |
| E3201, E3202, E3204 | A dependency library was built for another runtime, `_ITERATOR_DEBUG_LEVEL` or machine than the config |
| W3203 | A dependency library contains LTCG (/GL) objects (Doc 9 says E3203; it is a warning because link.exe restarts with /LTCG on its own) |
| E4101 | A file scanned for DLL imports is not a valid PE image |
| E4001 | Ninja not found |

## Acceptance status (Doc 16 §16.10)

| Item | Status |
|---|---|
| A1 clean Debug/Release builds run | Integration test, Windows + Linux CI |
| A2 second build is a no-op | Integration test |
| A3 header edit rebuilds exactly the including TUs; DLL implementation edit does not relink `app.exe` | Integration test (the no-relink part on Windows only) |
| A4 define change rebuilds only the affected target | Integration test |
| A5 no-op ≤ 1.25× hand-written CMake + Ninja | Open: needs the S1 method on Windows |
| A6 clangd in VS Code | Linux: ctest `integration.clangd` runs `clangd --check` (parse, hover, go-to-definition at each token) on every file of the skeleton and of a PCH + std_pch + unity project: 0 errors with clangd 18. The VS Code UI itself and the MSVC flavour (clangd reading `/Yu` and `/FI`) are not checked yet. |
| A7 the owner's smallest real project | Open: needs the project (Doc 17 Q17) |
| A8 CI green, layering green, no TODOs without issue links | CI (`tools/check_layering.py` also rejects bare TODOs) |
