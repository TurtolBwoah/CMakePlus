# M1 implementation notes

Decisions and deviations made while implementing the walking skeleton (Doc 16), for the
M1 retrospective.

## Deviations from the plan

| Plan | What was done | Why |
|---|---|---|
| M0 gate: spikes S1, S4, S6 before product code (Doc 12) | M1 started with only S2 done | The owner asked for implementation to continue. S1 is still needed for acceptance item A5 (no-op ≤ 1.25× CMake + Ninja) and to choose between `/showIncludes` and `/sourceDependencies`; M1 uses `deps = msvc` (`/showIncludes`), which Doc 16 §16.0 allows. |
| Objects in `out/<cfg>/<target>/` (Doc 5 §5.1) | `out/<cfg>/obj/<target>/<hash8>_<stem>.obj`; executables and DLLs in `out/<cfg>/bin/`, static and import libraries in `out/<cfg>/lib/` | A shared `bin/` means project DLLs are already next to the executables that load them, so no runtime-DLL copy action is needed for project targets (vcpkg DLLs in M2 still need one). A target named `bin` or `lib` cannot collide with these directories because they are one level below the config. |
| Per-action env wrapper (Doc 5 §5.13) | Ninja runs in the toolchain environment | ADR-004 |
| Linux in M4 | A minimal GCC/Clang backend exists now | CMake+ is developed partly on Linux; the backend lets the whole pipeline and the integration test run there. It is not a supported user platform yet. |
| Machine-global toolchain cache in `%LOCALAPPDATA%` (Doc 8 §8.1) | Per-project cache in `.cmakeplus/toolchains/` only | The per-project cache already removes `vcvarsall` from every build after the first. The shared cache comes with M2's user cache directory. |
| Bootstrap B1 (`bootstrap.ps1`, Doc 11 §11.2) | Not yet | Not on the M1 checklist; B0 (CMake) is the bootstrap for now. |
| Fuzz harness for the manifest parser (Doc 16 §16.4) | Not yet | Needs clang-cl/libFuzzer in CI; planned together with the nightly fuzz job (M2). |

## Error codes added

The format's error table (Doc 10 §10.5) is extended with:

| Code | Meaning |
|---|---|
| E0004 | A key or value that is part of format 1 but not implemented in this version |
| E0005 | TOML syntax error |
| E0006 | No `cmakeplus.toml` found |
| E0104 | Invalid project, target or config name |
| E0105 | `inherits` names an unknown config |
| E0106 | `inherits` cycle |
| E0107 | Unknown config requested on the command line |
| E0108 | A required key or table is missing |
| E0311 | A `sources` pattern is absolute or leaves the project directory |
| E0312 | A matched source file has a type cmakeplus cannot compile yet |
| E2002 | Two actions produce the same file (for example two targets with the same `output_name`) |
| E3001–E3004 | Toolchain discovery failures |
| E4001 | Ninja not found |

## Acceptance status (Doc 16 §16.10)

| Item | Status |
|---|---|
| A1 clean Debug/Release builds run | Integration test, Windows + Linux CI |
| A2 second build is a no-op | Integration test |
| A3 header edit rebuilds exactly the including TUs; DLL implementation edit does not relink `app.exe` | Integration test (the no-relink part on Windows only) |
| A4 define change rebuilds only the affected target | Integration test |
| A5 no-op ≤ 1.25× hand-written CMake + Ninja | Open: needs the S1 method on Windows |
| A6 clangd in VS Code | Open: manual check |
| A7 the owner's smallest real project | Open: needs the project (Doc 17 Q17) |
| A8 CI green, layering green, no TODOs without issue links | CI (`tools/check_layering.py` also rejects bare TODOs) |
