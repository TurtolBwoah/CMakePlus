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
| E0109 | `[target.X.test]` on a target whose type is not `test` |
| E0502 | `[workspace]`, `[configs]` or `[toolchain]` in a workspace member (they belong in the root) |
| E0503 | A literal workspace member directory has no `cmakeplus.toml` |
| E0504 | A `default_members` entry is not a member |
| E0505 | A member path is absolute or leaves the workspace root |
| W0501 | A members pattern matched no directory with a manifest |
| E0603 | A `[tools]` program was not found on PATH |
| E0604 | Two generate steps of one target have the same name |
| E0605 | `host_tool = true` on a target that is not an executable |
| E0606 | A generator exited successfully but did not write a declared output (build time) |
| E0411 | `type` set inside a `[[when]]` block (a target's kind cannot depend on cfg) |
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

## M2 progress

### `[[target.X.when]]` conditionals (Doc 10 §10.3–10.4)

- Implemented: the `cfg` grammar with `all`/`any`/`not`, the flags `windows`, `linux`, `macos`, `unix`, `debug_assertions`, and `os`/`arch`/`config`/`toolchain = "..."`. `env`, `feature` and `compiler_version` give E0004 for now.
- `debug_assertions` is true when the active config uses a debug runtime (`dynamic-debug` or `static-debug`), which is also when `NDEBUG` is not defined.
- `arch` is the host architecture until cross-compilation lands.
- Lists append in file order; `"=key"` (and `public."=key"`, etc.) replaces. Scalars (`output_name`, `subsystem`) override; two matching blocks with different values give E0420. E0421 (`NAME` vs `NAME=value`) is not checked yet.
- `when` blocks are applied in `model::buildModel`, so the manifest layer stays config-independent and the graph cache key already covers them through the manifest text and config.

### Test targets and `cmakeplus test` (Doc 4 §4.C.5, Doc 10)

- `type = "test"` builds like an executable (it lands in `out/<cfg>/bin`) and cannot be a dependency (E0203). `cmakeplus build` builds tests too, like CMake's `all`; `cmakeplus test [names]` builds only the selected tests and their dependencies.
- Defaults chosen here: timeout 1500 s (CTest's default); the working directory is the project root (like Cargo), or `working_dir` relative to it.
- Tests run in parallel (`-j`, default: hardware threads), each in its own Job Object / process group with the timeout enforced on the whole tree. Output is captured and printed for failures (and for every test with `-v`).
- On Windows, `PATH` is reduced to `out/<cfg>/bin` and the system directories (Doc 9, S2 finding). Elsewhere the environment is inherited; ELF tests find their `.so` files through `$ORIGIN` rpath.
- Exit codes: 0 all passed, 4 a test failed or timed out, 1 the build failed, 2 usage or project errors.
- `[target.X.test]` inside a `[[when]]` block is E0004 for now. Per-case parallelism (Catch2/GoogleTest list integration) and sharding are later work.
- `runProcess` now has a timeout and no longer waits for grandchildren that keep the output pipe open; on POSIX the capture pipe is created with `O_CLOEXEC` so parallel spawns cannot leak it into each other.

### Workspaces (Doc 10 §10.3)

- The root `cmakeplus.toml` lists `[workspace] members` (directory globs with `*`/`?` inside one segment; no `**`). Each member has its own manifest with `[project]`, `[defaults]` and targets. The root may have targets of its own.
- Target names are unique across the workspace (E0501), so `deps` name targets of any member directly.
- `[configs]` and `[toolchain]` are root-only (E0502): one build uses one set of configurations and one compiler. A member's `[defaults]` override the root's key by key; `cxx_std`/`c_std` come from the member's `[project]`, else the root's.
- Paths in a member are relative to the member directory. All outputs go to the root's `out/<cfg>`; progress lines and object names use paths relative to the root (`libs/core/src/a.cpp`).
- Running cmakeplus inside a member directory finds the workspace root (the nearest ancestor whose `[workspace]` lists the directory) and builds/tests only that member's targets (plus their deps). At the root, `default_members` limits the default build; without it everything is built.
- The no-op key covers every manifest's text and the directories listed while expanding member globs, so adding a member directory triggers a re-plan.
- Root target globs can still reach into member directories (e.g. `**/*.cpp` at the root); excluding member directories automatically is left for later.

### Generated sources: `[[target.X.generate]]` (Doc 10 §10.6, Doc 5 §5.4)

- Tools are `[tools.X]` entries (`find` on PATH at plan time, `extra_inputs`) or executable targets with `host_tool = true` (built in the same config until cross-compilation exists). The tool binary is an input of the step. `[tools] version`, `pool` and `generate`/`host_tool` inside `[[when]]` give E0004.
- Outputs land in `out/<cfg>/gen/<target>/` (not `out/<cfg>/<target>/gen/` as Doc 10 says, so a target named `bin` or `lib` cannot collide with the fixed output directories). The directory is a private include directory of the target, and public when any step sets `public_headers`.
- Outputs with a C/C++ source extension are compiled as part of the target; the rest are headers. Every compile of a target waits (order-only) for its own generated headers and the published ones of its dependencies.
- Write-if-changed: `${out:x}` points the tool at a staging path (`gen/<target>/.new/x`); the `cmakeplus __generate` wrapper moves changed files into place and leaves identical ones untouched, and the Ninja rule uses `restat`, so rerunning a generator with the same output rebuilds nothing downstream. `restat = false` always replaces.
- Include directories on command lines are now relative to the root (like other paths), so GCC/Clang depfiles name generated headers by the same path as the edge that produces them; MSVC's `/showIncludes` paths are made relative by Ninja itself. Without this a changed generated header was only noticed one build late.
- The no-op key now also covers the cmakeplus binary's mtime, so a rebuilt cmakeplus with the same version string re-plans.
- Not yet: E2101 (undeclared generated input) validation, caching of `cacheable` steps.

### Rebuild oracle and the input pre-pass (Doc 6 §6.4, §6.5.1, §6.8)

- `tests/oracle/oracle.py` with the `tests/oracle/small` corpus (static lib, shared lib, exe, generated header). After each mutation the incremental build is compared with a clean build at the same absolute path: same output set, byte-identical objects/libraries/executables/generated files, same program output. ctest runs the deterministic sequence (`oracle.small`, a few seconds); `--seed N --steps N` runs random sequences, and CI runs 50 of them nightly. Operators so far: edit .cpp/header, touch, behavior change, manifest define change, add/remove source, generator edit with identical output, generator input change, new included header, config switch, older-copy restore, shadowing header. Over-building is reported (action counts), not failed.
- Pre-pass (exec/prepass): after a successful build, `out/<cfg>/inputs.sig` records size, mtime, change time and file id of every input, including Ninja's discovered header deps (read straight from `.ninja_deps` v4). Before the next build, a changed signature removes the outputs of the actions that read the file, but only when Ninja would not see the change itself (input not newer than the outputs), so restat/early cutoff keeps working.
- Shadowing headers: for each discovered header found in search directory k (source dir, then -I/-isystem//I), the same relative name in each earlier directory is a candidate; its directory (or nearest existing ancestor) is watched by signature. When a watched directory changes and a candidate now exists, the compile's outputs are removed. MSVC's "directories of open include files" are not modelled; GCC built-in directories are not in the chain.
- Not yet: the oracle's crash injection, log corruption, environment and toolset operators; racy-window handling (same-tick writes); the shadow/vcpkg/unity corpora.

### Fuzzing (Doc 12 M2)

- `tests/fuzz/`: libFuzzer targets for the manifest parser (+ `applyWhens`), cfg expressions (with a canonical-text round-trip check), generate placeholders, glob matching, the `.ninja_deps` reader and the toolchain-capture parsers. Configure with Clang and `-DCMAKEPLUS_FUZZ=ON` to get ASan/UBSan fuzzers; otherwise each target is built with a replay driver and its seed corpus runs as a ctest (`fuzz.*.replay`).
- First local run: 150 s per target, about 35 million inputs in total, no crashes, hangs or sanitizer reports.
