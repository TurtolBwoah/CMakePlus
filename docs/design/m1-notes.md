# M1 implementation notes

Decisions and deviations made while implementing the walking skeleton (Doc 16), for the
M1 retrospective.

## Deviations from the plan

| Plan | What was done | Why |
|---|---|---|
| M0 gate: spikes S1, S4, S6 before product code (Doc 12) | M1 started with only S2 done | The owner asked for implementation to continue. S1 is still needed for acceptance item A5 (no-op ≤ 1.25× CMake + Ninja) and to choose between `/showIncludes` and `/sourceDependencies`; M1 uses `deps = msvc` (`/showIncludes`), which Doc 16 §16.0 allows. |
| Objects in `out/<cfg>/<target>/` (Doc 5 §5.1) | `out/<cfg>/obj/<target>/<hash8>_<stem>.obj`; executables and DLLs in `out/<cfg>/bin/`, static and import libraries in `out/<cfg>/lib/` | A shared `bin/` means project DLLs are already next to the executables that load them, so no runtime-DLL copy action is needed for project targets (vcpkg DLLs in M2 still need one). A target named `bin` or `lib` cannot collide with these directories because they are one level below the config. |
| Per-action env wrapper (Doc 5 §5.13) | Ninja runs in the toolchain environment | ADR-004 |
| Linux in M4 | A minimal GCC/Clang backend exists now | Kestrel is developed partly on Linux; the backend lets the whole pipeline and the integration test run there. It is not a supported user platform yet. |
| Machine-global toolchain cache in `%LOCALAPPDATA%` (Doc 8 §8.1) | `.kestrel/toolchains/` per project, plus a copy per user in the `toolchains` folder of the user cache (`~/.cache/kestrel`, `%LOCALAPPDATA%\kestrel`) that new projects start from | The probes cost 0.1 to 0.8 s per checkout with GCC and Clang, and `vcvarsall` seconds. A copy is used only while its files are unchanged and the same linkers are on `PATH`. A developer prompt is never shared, and `vswhere` still runs once per project to notice a newer Visual Studio. |
| Bootstrap B1 (`bootstrap.ps1`, Doc 11 §11.2) | Not yet | Not on the M1 checklist; B0 (CMake) is the bootstrap for now. |
| Fuzz harness for the manifest parser (Doc 16 §16.4) | Done in M2 | `tests/fuzz` (libFuzzer with Clang on Linux; see "M2 progress" and "M6 progress"). Not in CI yet. |

## Error codes added

The format's error table (Doc 10 §10.5) is extended with:

| Code | Meaning |
|---|---|
| E0004 | A key or value that is part of format 1 but not implemented in this version |
| E0005 | TOML syntax error |
| E0006 | No `kestrel.toml` found |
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
| E0010 | `kestrel explain` was given a path that is not part of the build |
| E4002 | A Ninja query (`-n -d explain`, `-t deps`) failed |
| E0801 | The `[cache]` launcher program does not exist or the backend is not on PATH |
| E0503 | A literal workspace member directory has no `kestrel.toml` |
| E0504 | A `default_members` entry is not a member |
| E0505 | A member path is absolute or leaves the workspace root |
| W0501 | A members pattern matched no directory with a manifest |
| E0603 | A `[tools]` program was not found on PATH |
| E0604 | Two generate steps of one target have the same name |
| E0605 | `host_tool = true` on a target that is not an executable |
| E0606 | A generator exited successfully but did not write a declared output (build time) |
| E0411 | `type` set inside a `[[when]]` block (a target's kind cannot depend on cfg) |
| E0311 | A `sources` pattern is absolute or leaves the project directory |
| E0312 | A matched source file has a type kestrel cannot compile yet |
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
| E3102, E3103 | User-owned `vcpkg.json` lacks a dependency, or is missing / not generated by kestrel |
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

## M2 progress

### `[[target.X.when]]` conditionals (Doc 10 §10.3–10.4)

- Implemented: the `cfg` grammar with `all`/`any`/`not`, the flags `windows`, `linux`, `macos`, `unix`, `debug_assertions`, and `os`/`arch`/`config`/`toolchain = "..."`. `env`, `feature` and `compiler_version` give E0004 for now.
- `debug_assertions` is true when the active config uses a debug runtime (`dynamic-debug` or `static-debug`), which is also when `NDEBUG` is not defined.
- `arch` is the host architecture until cross-compilation lands.
- Lists append in file order; `"=key"` (and `public."=key"`, etc.) replaces. Scalars (`output_name`, `subsystem`) override; two matching blocks with different values give E0420. E0421 (`NAME` vs `NAME=value`) is not checked yet.
- `when` blocks are applied in `model::buildModel`, so the manifest layer stays config-independent and the graph cache key already covers them through the manifest text and config.

### Test targets and `kestrel test` (Doc 4 §4.C.5, Doc 10)

- `type = "test"` builds like an executable (it lands in `out/<cfg>/bin`) and cannot be a dependency (E0203). `kestrel build` builds tests too, like CMake's `all`; `kestrel test [names]` builds only the selected tests and their dependencies.
- Defaults chosen here: timeout 1500 s (CTest's default); the working directory is the project root (like Cargo), or `working_dir` relative to it.
- Tests run in parallel (`-j`, default: hardware threads), each in its own Job Object / process group with the timeout enforced on the whole tree. Output is captured and printed for failures (and for every test with `-v`).
- On Windows, `PATH` is reduced to `out/<cfg>/bin` and the system directories (Doc 9, S2 finding). Elsewhere the environment is inherited; ELF tests find their `.so` files through `$ORIGIN` rpath.
- Exit codes: 0 all passed, 4 a test failed or timed out, 1 the build failed, 2 usage or project errors.
- `[target.X.test]` inside a `[[when]]` block is E0004 for now. Per-case parallelism (Catch2/GoogleTest list integration) and sharding are later work.
- `runProcess` now has a timeout and no longer waits for grandchildren that keep the output pipe open; on POSIX the capture pipe is created with `O_CLOEXEC` so parallel spawns cannot leak it into each other.

### Workspaces (Doc 10 §10.3)

- The root `kestrel.toml` lists `[workspace] members` (directory globs with `*`/`?` inside one segment; no `**`). Each member has its own manifest with `[project]`, `[defaults]` and targets. The root may have targets of its own.
- Target names are unique across the workspace (E0501), so `deps` name targets of any member directly.
- `[configs]` and `[toolchain]` are root-only (E0502): one build uses one set of configurations and one compiler. A member's `[defaults]` override the root's key by key; `cxx_std`/`c_std` come from the member's `[project]`, else the root's.
- Paths in a member are relative to the member directory. All outputs go to the root's `out/<cfg>`; progress lines and object names use paths relative to the root (`libs/core/src/a.cpp`).
- Running kestrel inside a member directory finds the workspace root (the nearest ancestor whose `[workspace]` lists the directory) and builds/tests only that member's targets (plus their deps). At the root, `default_members` limits the default build; without it everything is built.
- The no-op key covers every manifest's text and the directories listed while expanding member globs, so adding a member directory triggers a re-plan.
- Root target globs can still reach into member directories (e.g. `**/*.cpp` at the root); excluding member directories automatically is left for later.

### Generated sources: `[[target.X.generate]]` (Doc 10 §10.6, Doc 5 §5.4)

- Tools are `[tools.X]` entries (`find` on PATH at plan time, `extra_inputs`) or executable targets with `host_tool = true` (built in the same config until cross-compilation exists). The tool binary is an input of the step. `[tools] version`, `pool` and `generate`/`host_tool` inside `[[when]]` give E0004.
- Outputs land in `out/<cfg>/gen/<target>/` (not `out/<cfg>/<target>/gen/` as Doc 10 says, so a target named `bin` or `lib` cannot collide with the fixed output directories). The directory is a private include directory of the target, and public when any step sets `public_headers`.
- Outputs with a C/C++ source extension are compiled as part of the target; the rest are headers. Every compile of a target waits (order-only) for its own generated headers and the published ones of its dependencies.
- Write-if-changed: `${out:x}` points the tool at a staging path (`gen/<target>/.new/x`); the `kestrel __generate` wrapper moves changed files into place and leaves identical ones untouched, and the Ninja rule uses `restat`, so rerunning a generator with the same output rebuilds nothing downstream. `restat = false` always replaces.
- Include directories on command lines are now relative to the root (like other paths), so GCC/Clang depfiles name generated headers by the same path as the edge that produces them; MSVC's `/showIncludes` paths are made relative by Ninja itself. Without this a changed generated header was only noticed one build late.
- The no-op key now also covers the kestrel binary's mtime, so a rebuilt kestrel with the same version string re-plans.
- `cacheable = true` steps are stored in Kestrel's own cache (`[cache] backend = "kestrel"`), keyed by the tool, the arguments and the declared inputs (`${in:}` files, `extra_inputs`, the tool itself). A restore keeps unchanged outputs' mtimes, like the generator wrapper does. With sccache/ccache, or without `cacheable`, steps always run. Test: `features_test.py test_cacheable_generate`.
- E2101 (Doc 5 §5.4): after every build that ran steps, the dependency log is checked. A compile that read a file under `out/<cfg>/` must be ordered after the step that produces it (through inputs, implicit inputs or order-only edges, transitively). Files kestrel writes while planning (unity chunks, PCH wrappers) are exempt. Two cases: nothing declares the file (a generator's side effect), or its producer is not an ancestor (a race: a clean or parallel build can read it too early). The offending objects are deleted, so the error repeats until the manifest is fixed. Test: `features_test.py test_undeclared_generated_input`.

### Rebuild oracle and the input pre-pass (Doc 6 §6.4, §6.5.1, §6.8)

- `tests/oracle/oracle.py` with the `tests/oracle/small` corpus (static lib, shared lib, exe, generated header). After each mutation the incremental build is compared with a clean build at the same absolute path: same output set, byte-identical objects/libraries/executables/generated files, same program output. ctest runs the deterministic sequence (`oracle.small`, a few seconds); `--seed N --steps N` runs random sequences, and CI runs 50 of them nightly. Operators so far: edit .cpp/header, touch, behavior change, manifest define change, add/remove source, generator edit with identical output, generator input change, new included header, config switch, older-copy restore, shadowing header, header deletion (with its include), files edited while a build runs (Doc 6 §6.5.3), crash injection (the build and all its children are killed when the k-th action starts) and log corruption (the last 1–100 bytes of `.ninja_log`, `.ninja_deps`, `inputs.sig` or `graph.bin` truncated or garbled). Over-building is reported (action counts), not failed.
- Pre-pass (exec/prepass): after a successful build, `out/<cfg>/inputs.sig` records size, mtime, change time and file id of every input, including Ninja's discovered header deps (read straight from `.ninja_deps` v4). Before the next build, a changed signature removes the outputs of the actions that read the file, but only when Ninja would not see the change itself (input not newer than the outputs), so restat/early cutoff keeps working.
- Shadowing headers: for each discovered header found in search directory k (source dir, then -I/-isystem//I), the same relative name in each earlier directory is a candidate; its directory (or nearest existing ancestor) is watched by signature. When a watched directory changes and a candidate now exists, the compile's outputs are removed. MSVC's "directories of open include files" are not modelled; GCC built-in directories are not in the chain.
- Crash injection found one difference: GNU `ar` killed mid-write leaves its temporary archive (`stXXXXXX`) next to the library. It is debris nothing reads, so the oracle ignores it. After a killed build, `inputs.sig` is stale (it is written at the end). The pre-pass keeps an output whose mtime is later than both the input's mtime and its change time: it was built from the current content. The change time cannot be set back, so an older-copy restore still invalidates. The next build only redoes what the killed build did not finish.
- Files changed during a build (Doc 6 §6.5.3): the build touches `out/<cfg>/.build-start` before Ninja starts and uses its mtime as the start stamp (same clock and granularity as the file system). An input outside the build folder whose mtime or change time is after it (strictly: a file saved in the same clock tick just before the build is not flagged) is recorded as racy in `inputs.sig`, a note is printed, and the next build reruns what reads it. Without this the oracle's mid-build edit operator finds stale objects within two seeds. The cache already refused to store such compiles.
- Not yet: the oracle's environment and toolset operators (MSVC `CL`/`INCLUDE`, two toolsets: Windows); racy-window handling (same-tick writes); the shadow/vcpkg/unity corpora.

### Fuzzing (Doc 12 M2)

- `tests/fuzz/`: libFuzzer targets for the manifest parser (+ `applyWhens`), cfg expressions (with a canonical-text round-trip check), generate placeholders, glob matching, the `.ninja_deps` reader and the toolchain-capture parsers. Configure with Clang and `-DKESTREL_FUZZ=ON` to get ASan/UBSan fuzzers; otherwise each target is built with a replay driver and its seed corpus runs as a ctest (`fuzz.*.replay`).
- First local run: 150 s per target, about 35 million inputs in total, no crashes, hangs or sanitizer reports.
- `pkg_fuzz`: the JSON reader, usage-file blocks, File API fragments, the probe cache format (round-trip check) and the COFF archive reader; `ninja_deps_fuzz` also feeds the PE import reader. About 15 million inputs in total, no findings. (These runs instrumented only the fuzz drivers; with coverage in every module the manifest fuzzer later found a toml++ bug: see "M6 progress".)

### vcpkg provider (Doc 9)

- Manifest: `[dependencies]` (version string, or `version`, `features`, `default_features`, `targets`, `release_in_debug`, `platform`, `manual`), `[vcpkg]` (`manifest`, `baseline`, `root`, `binary_sources`, `linkage`, `release_in_debug`), and `packages`/`public_packages` on targets and in `[[when]]` blocks. A reference is `port`, `port::Selector` (picks the CMake target named `Selector` or `*::Selector`) or `pkg:port`. Dependencies are declared once, in the workspace root.
- Resolve phase (`src/pkg`, called from `prepare`): writes `vcpkg.json` (sorted, `$comment` marker, `builtin-baseline`), the target and host overlay triplets in `.kestrel/triplets/`, locates vcpkg (`[vcpkg] root`, `VCPKG_ROOT`, the VS-bundled copy, PATH) and runs `vcpkg install` into `out/vcpkg_installed` only when `depsHash` (vcpkg.json, vcpkg-configuration.json and its overlay trees, triplets, vcpkg binary, arguments, compilers) or the installed tree (`vcpkg/status` and each port's `vcpkg_abi_info.txt`) differs from `.kestrel/vcpkg.stamp`. Output goes to `out/logs/vcpkg-*.log`; with `-v` it streams.
- Usage: one CMake configure of `.kestrel/probe/<setHash>/` (Ninja Multi-Config, Debug and Release, the vcpkg toolchain, the project's compilers), one subdirectory per package reference so imported targets are attributable. Order: `targets` override or selector, then usage-file blocks (first that resolves wins), then the port's config packages from `info/*.list`. Read back through File API codemodel-v2; baseline subtraction for compile tokens, defines and link flags; `-std=`/`/std:` tokens dropped; libraries kept in order. Results are cached in the probe directory and keyed by the generated probe text plus the installed ABI files. `manual = {...}` skips the probe. Package includes are external (`-isystem`, `/external:I`); absolute library paths become link inputs, so a rebuilt dependency relinks.
- Debug/Release: configs with a debug runtime consume the Debug variant, others Release. Global `release_in_debug` builds the triplet release-only and rewrites the debug runtime to the release one (E0701 if a config sets a debug runtime explicitly); per-package `release_in_debug` uses that package's release variant.
- `kestrel deps` prints the resolved usage per reference; `kestrel deps install` forces a `vcpkg install`.
- Verified on Linux with a local overlay port (`tests/integration/vcpkg_test.py`, needs `VCPKG_ROOT`): install, reuse across configs, 8 ms no-op, port change reinstalls and relinks, E3110, E3102, manual. Real registry ports could not be installed here (port downloads are blocked in this environment).
- Deviations: version strings are passed to vcpkg as `version>=` verbatim, and vcpkg requires an exact version from its database, so `fmt = "11"` must be written `fmt = "11.0.2"` (vcpkg says "no version database entry"). Triplet names use `msvc1444` instead of `v14.44`. The probe cache is per project, not yet shared under the user cache dir. vcpkg output is captured (not condensed live progress). Resolve errors exit with 2.
- CPS (§9.6 step 2): a port whose installed-file list has a `.cps` under `share/cps` or `lib/cps` is read directly: `@prefix@` from `cps_path` or `prefix`, the selected components (selector, `targets`, else `default_components`, else all), `requires`/`compile_requires`/`link_requires` across components and sibling `<package>.cps` files, `definitions` (`*` then `cpp`), list or per-language `includes`/`compile_flags`, `location`/`link_location`, and per-configuration overrides (Debug uses a `debug` entry, Release a `release` entry or the package's preferred order). If anything fails, the probe is used and the reason is printed with `-v`. Tested with synthetic files and a header-only overlay port. Not yet: `compile_features`, `link_languages`, version checks on `requires`.
- Runtime DLLs (§9.6.1): on Windows, every executable or DLL that links package libraries gets a `DLLS` action after its link. `kestrel __deploy-dlls` reads the PE import and delay-load tables natively, finds each DLL (case-insensitively) in the package `bin` folder of the usage variant in use, copies it next to the image unless an identical copy is there, and repeats for the copied DLLs. Its stamp is restat, and its depfile names the source DLLs, so a reinstalled DLL is copied again. On Linux, dynamic triplets work through the rpath CMake reports in the link fragments.
- Compatibility (§9.8): while planning an MSVC or clang-cl config, each package `.lib` is read (COFF archive members, normal and /bigobj objects) for `/FAILIFMISMATCH` RuntimeLibrary and `_ITERATOR_DEBUG_LEVEL` and the machine type; a mismatch with the config stops before linking. Results are cached in `.kestrel/libinfo.txt` by path, size and mtime. Not yet: the `@comp.id` toolset-version check.
- Not yet (Windows work): `deps why`/`deps update`, `kestrel deps bootstrap`, retrying the probe without a failing package, the hermetic PATH for tests using the triplet's `bin`.

## M3 progress

### `[cache]`: sccache or ccache as a compiler launcher (Doc 12 M3, Doc 7 §7.11)

```toml
[cache]
backend = "sccache"            # or "ccache", or "none"
program = "tools/sccache.exe"  # optional; otherwise the backend is looked up on PATH
```

- Only compile commands in `build.ninja` get the launcher. Links, archives, generators and DLL deployment do not, and `compile_commands.json` shows the plain compiler so clangd is unaffected.
- `/Z7` is already the only MSVC debug-info mode (decision D5), so sccache can cache MSVC objects without extra flags.
- The resolved launcher path is part of the no-op key: deleting or upgrading it re-plans, and a missing one is E0801.
- `[cache]` belongs in the workspace root (E0502 in a member).
- Not yet: a launcher installed earlier on PATH after the last plan is not noticed until something else re-plans. (Kestrel's own cache came in M5.)

### Team cache through the launcher: `[cache] remote` (Doc 18 L2, Doc 7 §7.10)

```toml
[cache]
backend = "sccache"
remote = "s3://acme-build-cache/game"   # or gs://, azblob://, redis(s)://, https:// (WebDAV)
mode = "auto"                           # default; or "read-only", "read-write"
```

- The URL becomes the launcher's own variables, set on ninja's environment: `SCCACHE_BUCKET` + `SCCACHE_S3_KEY_PREFIX` (s3), `SCCACHE_GCS_BUCKET`/`_KEY_PREFIX` (gs), `SCCACHE_AZURE_BLOB_CONTAINER`/`_KEY_PREFIX` (azblob), `SCCACHE_REDIS_ENDPOINT`, `SCCACHE_WEBDAV_ENDPOINT`, each with its `*_RW_MODE`. ccache takes `http(s)://`, `redis(s)://` and `file://` as `CCACHE_REMOTE_STORAGE` (with ` read-only` appended when reading only).
- `SCCACHE_BASEDIRS` / `CCACHE_BASEDIR` is the project root, so checkouts at different paths share entries (portable mode proper, Doc 7 §7.6, waits for our own cache and spike S6).
- `mode = "auto"`: read-write on CI (`CI`, `TF_BUILD` or `JENKINS_URL` set, and not `false`/`0`), read-only elsewhere, as in the trust model. `KESTREL_CACHE_MODE=read-only|read-write` overrides on one machine. Whether this machine writes is part of the no-op key.
- Credentials and region stay out of the manifest: sccache reads `AWS_*`, `SCCACHE_REGION`, `SCCACHE_ENDPOINT`, `SCCACHE_AZURE_CONNECTION_STRING` and so on from the user's environment as usual. Variables Kestrel sets win over the user's.
- The sccache server keeps the storage it started with, so when the variables change (stamp in `out/<cfg>/launcher-env.txt`) Kestrel runs `sccache --stop-server` before building; the first compile starts a server with the new settings. The server is per user, so two projects with different remotes restart it when you alternate between them.
- Errors: `remote` without a backend, or `mode` without `remote` (E0108); a URL the backend cannot use (E0110).
- Deviations: no `explain --cache` or hit-rate reporting (use `sccache --show-stats`); `kestrel init` does not write the commented `[cache]` section yet (no `init` command yet).

### `kestrel explain` and `build --explain` (Doc 12 M3, Doc 11 §11.6)

- `explain <path>` accepts a path relative to the current directory or the project root, or a target name (its main output). It plans like `build` (same no-op fast path) and builds nothing.
- Sources show their target and the `sources` pattern with file and line (also inside `[[when]]` blocks). Headers are found in the header lists Ninja recorded during the last build. Outputs show their action, declared inputs and the number of recorded headers.
- The status comes from `ninja -n -d explain` on the relevant outputs, with Ninja's messages rewritten ("X is older than its input Y", "has a different command line than when it was built"). `build --explain` passes `-d explain` through unchanged, which is the "same engine" Doc 11 asks for.
- Deviation: the "why" is Ninja's, so it covers the mtime and command-line checks. Changes found only by kestrel's own pre-pass (an input replaced with an older copy, Doc 6 §6.4) are not reported, because `explain` must not touch files. `explain --cache` waits for kestrel's own cache.

### Profiler: `trace.json` and `kestrel report` (Doc 4 §4.B.6, Doc 12 M3)

- New module `profile` (layer 8, depends on `graph`), pure functions only: it reads `.ninja_log` (v5–v7), maps records to graph actions (one step per action even with several outputs), assigns trace lanes, computes the critical path and renders the report.
- After every build that ran steps, `out/<config>/trace.json` is rewritten with the steps of that run (the log is read from its size before the run; if Ninja recompacted it, the trailing records with non-decreasing end times are used). A no-op build keeps the previous trace.
- `kestrel report` uses the newest record of every output, so its "full build" critical path and per-target times are estimates from mixed runs. It says how many of the graph's actions have a timing.
- `report --pch` (Doc 18 L6 suggest mode): for each target with 3 or more C++ files, the `#include <...>` headers that at least half of them include directly, minus headers found in the target's own `-I`//`/I` folders (project headers change too often). Targets are ranked by their latest compile time, and a ready-to-paste `pch.h` is printed. Ranking uses include counts, or measured parse time when the last build used `--time-trace` (see "M6 progress"; the outermost include of each candidate per compile).
- `build --flamegraph[=<file>]` / `report --flamegraph` (owner request; replaced a first heatmap version the owner did not like): a standalone SVG flame graph, root = all step time, then target, then the source's folders and file (other steps are one frame), widths = latest duration per step. Hover shows time and share, click zooms (embedded script). With the own cache, the build keeps each step's cache status in `out/<config>/cache-status.txt`; `report` prints "cache: N steps restored", trace events get a `cache` arg and flame graph tooltips say "restored from the cache".
- `--log=debug` prints Kestrel's own phase times around Ninja (pre-pass, ninja, trace, signatures, E2101 check).
- `pch <target> [--apply]`: shows one target's suggestion; `--apply` writes `<literal folder of the first sources pattern>/pch.h` (or `<target>_pch.h` if taken) and inserts `pch = "..."` right after the `[target.<name>]` line of the declaring manifest, after checking that the edited manifest still parses. It refuses when the target already sets `pch` or `pch_reuse_from`, or when no `[target.<name>]` line exists (dotted or inline definitions).
- Not yet: queue wait per action (needs the native executor), MSVC per-header cost (`/d1reportTime`). Clang per-header cost came later (`build --time-trace`, "M6 progress").

### Early cutoff on unchanged objects (Doc 18 L4, Doc 5 §5.13)

- Every compile runs through `kestrel __preserve-mtime <obj> -- <compiler...>` under a `compile_restat` rule (`restat = 1`). When the new object equals the old one (byte for byte, or after zeroing the COFF header timestamp that MSVC writes without `/Brepro`), the wrapper puts the old mtime back and Ninja skips the archive and the links that depend on it. A comment or whitespace edit that keeps line numbers (so debug info is the same) now costs only its compiles.
- It is only an optimization: a compiler whose output is not reproducible just means no cutoff. PCH builds are not wrapped (`.gch` files are not reproducible).
- The wrapper is the running binary (`/proc/self/exe` or `GetModuleFileNameW`), not `kestrel` next to it, so a renamed or staged binary (self-hosting stage 2) works. The no-op key now holds the binary's path as well as its mtime.
- Cost: one extra process per compile and two reads of the object. Gate G1 (native executor) is where that overhead gets measured.
- Not yet: MSVC objects without `/Brepro` may differ in more than the header timestamp; this is untested on real MSVC (CI blocked).

### Precompiled headers (Doc 8 §8.6, Doc 6 §6.6)

- `pch = "path"` on a target, relative to its manifest. kestrel writes a wrapper `out/<cfg>/obj/<t>/pch/kestrel_pch.hxx` that includes the header, builds it once per target in a `PCH` step, and force-includes it into every C++ compile of the target (C files are left alone), so sources need no `#include "pch.h"`.
- GCC/Clang: the wrapper is compiled with `-x c++-header` to `kestrel_pch.hxx.gch`, and users pass `-include <wrapper> -Winvalid-pch` (both compilers look for `<wrapper>.gch` first; clangd ignores a GCC `.gch` with a warning). MSVC: a stub `kestrel_pch.cxx` is compiled with `/Yc<wrapper> /Fp<t>.pch /FI<wrapper>`; users get `/Yu<wrapper> /Fp<t>.pch /FI<wrapper>`, and the stub's object is linked into the target and every target that reuses the PCH (it carries the `/Z7` type information).
- `pch_reuse_from = "core"` uses core's PCH when all compile settings match; otherwise E0424 lists what differs. On Linux an optimized executable cannot reuse a library's PCH (`-fPIC` differs; debug builds use it everywhere).
- `pch`, `pch_reuse_from` and `unity_exclude` are not allowed in `[[when]]` blocks yet (E0004).
- PCH caching (own cache), `report --pch` and `std_pch` came later; see below and "M6 progress". With `[cache] backend = "sccache"`, MSVC compiles that use a PCH are not cached by sccache.

### Unity builds (Doc 8 §8.7, Doc 6 §6.6)

- `unity = { enabled = true }` in `[configs.X]` (inherited). Off unless a config enables it. Without `batch`, the project's source count sets it (4, 8 or 16). The machine's cores do not, so object files are the same everywhere.
- Targets with the same sources and settings share chunks, as they share single sources (rocksdb's static and shared library).
- Clashes: vendored Ninja patch 12 lets a chunk that never compiled, or a first link of chunks, fail without stopping the build and leaves the errors in `<output>.unity-failed`. `buildOutputs` then puts the sources that the errors name into `out/<cfg>/unity-unsafe.txt`, plans again and builds the rest, up to every failed chunk's members from the third round on. Isolated sources leave after the split into chunks, so other chunks do not change. A failure after a first success is a real error and is shown. With another Ninja (`KESTREL_NINJA`) a clash is an error, as before.
- C++ sources of each target, sorted by path, are cut into chunks: a chunk ends after a path whose hash is 0 mod `batch`, or at `2 × batch` files. Adding a file changes about one chunk (unit-tested: at most two). A chunk of one file compiles the file itself.
- Chunk files are `out/<cfg>/obj/<t>/unity/unity_<hash of first member>.cxx`, written write-if-changed before Ninja runs (no generator step), and include members by absolute path. Members are implicit inputs of the chunk's compile.
- `unity_exclude` globs and C sources always compile on their own. `compile_commands.json` lists each member with the chunk's flags.
- Edit isolation (Doc 18 L5): before each build, unity members modified after their chunk's object was written leave the chunk and compile on their own (the chunk recompiles once), so the next edit of that file recompiles only it. The set is stored in `out/<cfg>/unity-isolated.txt` (reset by `clean`) and is part of the no-op key. When kestrel re-plans and git is available, tracked files equal to `HEAD` rejoin their chunk (`git ls-files` minus `git diff --name-only HEAD`). Untracked files, and everything without git, stay isolated until `clean`. Deviation: "modified in the git working tree" only takes effect for files edited since the last build or at a re-plan, so the no-op path never runs git.
- When chunks change, unity files the new plan no longer writes are deleted (found by the oracle: Ninja's `cleandead` only knows build outputs).
- Oracle (M3 acceptance "PCH/unity pass the oracle"): `tests/oracle/unity` is the small corpus plus 36 core sources, PCHs for core and gfx, and unity in debug and release; ctest `oracle.unity` runs the deterministic sequence with two new operators (edit a unity member, edit the PCH header), the nightly job runs random seeds on both corpora. The clean side copies `unity-isolated.txt` (same isolation set, Doc 18 L5), and `.gch`/`.pch` files are compared by presence only because they are not byte-reproducible. Locally: deterministic sequence plus 6 random seeds, zero divergences.
- `check --unity` (Doc 18 §18.6): plans the config twice into `out/check-unity` (unity on, no isolation) and `out/check-single` (unity off), compiles only the unity chunks and then only their members with `ninja -k 0`, and reports each failure with the first compiler lines. Chunk members named in the errors are offered as a `unity_exclude` line. Exit code 1 when something fails. Not yet: comparing the two builds' symbols ("reports differences" beyond compile errors).

### Self-hosting, stage B2 (Doc 11 §11.2)

- `kestrel.toml` at the repository root mirrors `CMakeLists.txt`: one static library per module with `public.includes = ["src/<m>/include"]` and `public_deps` along the allowed layering edges, BLAKE3 split into one target per SIMD file (per-file flags do not exist in the format, so `-mavx2` etc. live on separate targets), toml++ as a source-less static target that only carries includes and defines, a source-less `flags` target that gives every module the warning flags, and one `type = "test"` target per unit-test suite.
- The tests find fixtures through `KESTREL_SOURCE_DIR`/`KESTREL_TEST_TMP`. The manifest has no path variables, so they are defined as expressions (`std::filesystem::current_path()`, `std::filesystem::absolute("out/test-tmp/<m>")`), which works because `kestrel test` runs tests in the manifest directory.
- Ninja is not built in B2; kestrel uses the B0 ninja, `KESTREL_NINJA` or PATH.
- `tests/selfhost/selfhost_test.py` (ctest `selfhost`, label `slow`, about 2.5 minutes on 4 cores): stage 2 built by the B0 binary, stage 3 built by stage 2 after `clean`, unit tests pass on both, no warnings, binaries bitwise identical. Verified on Linux with GCC 13 (release config: `determinism = "strict"`). Not yet verified with MSVC.

### Validation errors of Doc 10 §10.5: where each is tested (M2 acceptance 5)

| Code | Test |
|---|---|
| E0001, E0101, E0102, E0103, E0201, E0202, E0203, E0401, E0402, E0601, E0602, E2001, E0002, E0421, E0422, E0423 | golden conformance manifests in `tests/manifest/format-1/invalid/` |
| W0301, E0310 | `tests/unit/model/model_test.cpp` (they need the file system) |
| E0420 | `tests/unit/manifest/cfg_test.cpp` (`applyWhens`) |
| E0501 | `tests/unit/manifest/workspace_test.cpp` |
| E0701 | `tests/unit/model/model_test.cpp` (packages: release_in_debug) |

E0002 is reported for `modules` in format 1. E0421 is reported for `NAME` and `NAME=value` (or two values) in one `defines` list: one config, one visibility of a target, or one `[[when]]` block.

## M4 progress

### clang-cl (Doc 12 M4, Doc 8 §8.3)

- `[toolchain] prefer = ["clang-cl"]`, or `KESTREL_TOOLCHAIN=clang-cl` for one shell or CI job (a comma-separated list also works; it replaces `prefer`).
- Discovery: the MSVC environment first (developer prompt or vswhere + vcvarsall, as for MSVC), then `clang-cl.exe` on that environment's PATH (vcvars adds Visual Studio's bundled LLVM), on our PATH, or in `%ProgramFiles%\LLVM\bin`. `lld-link.exe` and `llvm-lib.exe` next to it are used when present, else `link.exe` and `lib.exe`. `clang-cl --version` gives the version; results are cached in `.kestrel/toolchains/clang-cl.txt` with file stamps and the MSVC fingerprint.
- Options: the MSVC mapping, except no `/Zc:preprocessor` (clang already conforms), no `/RTC1` (ignored by clang-cl), `/Ob2` instead of `/Ob3`, and `warnings = "max"` as `/W4 -Wextra` (clang-cl's `/Wall` is `-Weverything`). The `/showIncludes` prefix is always English.
- Incremental links of link.exe get `last_function.obj`, which the planner writes: one unused function in a section behind all other code. link.exe (seen with VS 2022 and 2026) books the free space of `.pdata` on the entry of the function with the highest address, and can add the space of objects that it replaces. When that function's own object changes later, link.exe clears the booked size from that entry's place on. This can reach over `.idata`, `.tls` and `.reloc`, and the link then fails with `LNK1136: invalid or corrupt file` on its own output. A last function that never changes keeps this from happening.
- lld-link has no incremental linking: Debug links use `/INCREMENTAL:NO /OPT:NOREF /OPT:NOICF` and declare no `.ilk`.
- vcpkg ports still build with `cl.exe` and the same toolset (same ABI), so the package set is shared with MSVC configs; `.lib` compatibility checks run as for MSVC.
- Not yet: a clang-cl run on real Windows (CI job added, blocked by billing); the lld-link-by-default-for-MSVC probe (Doc 18 L3).

### Benchmark harness (Doc 13)

- `bench/harness/bench.py` + `scenarios.toml` + `gen_synthetic.py`; results in `bench/results/<version>/`, summary in `bench/README.md`. ctest `bench.smoke` runs it on a tiny project.
- Deviations: wall clock only (no ETW/Job Object CPU, memory or I/O yet); the CMake build step is `ninja -C` (not `cmake --build`); the synthetic project stands in for the Doc 13 §13.6 projects until they are ported.
- Found and fixed with it: the no-op path read `.ninja_deps` twice and rewrote `inputs.sig` (with fsync) on every build. Now the pre-pass stats the recorded files first and loads the deps log only when one changed, and signatures are recorded only when `.ninja_log` grew.
- Doc 19 P10: file checks go through `NtQueryInformationByName` on Windows (one call, no open; a handle is the fallback for symbolic links and unusual paths), and the pre-pass, the up-to-date check and the response-file check use several threads (`platform::forEachRange`). The shadow candidates (one line per source, header and earlier include folder; 25 MB of a 2,001-source project's `inputs.sig`) moved to `out/<cfg>/shadows.sig`, read only when a watched folder changed. `inputs.sig` ends with that file's hash: a missing, damaged or newer shadow file is recomputed from `.ninja_deps`, and an `inputs.sig` without the last line counts as absent.
- Fixed with it: a header found through a folder that lies inside another searched folder (`-Ia -Ia/inc`) was taken to be named from the outer one, so a new `a/value.h` did not rebuild what had read `a/inc/value.h`, and the own cache returned the old object. Both now consider every folder that holds the header (cache schema `kestrel-cache-3`).

### Visual Studio Open Folder files (Doc 4 §4.C.6, Doc 17 Q6, spike S10; roadmap M5, done early)

- `kestrel ide vs` writes `.vs/tasks.vs.json` (Build and Clean bound to the first config, plus build/clean/test tasks per config), `.vs/launch.vs.json` (one F5 entry per program and test per config) and `CppProperties.json` (IntelliSense include folders and defines per config: the union over the config's compiles).
- On request only: `CppProperties.json` lands in the project root, and generating it on every build would surprise people.
- Not yet: spike S10 itself (VS 2022 on Windows: do F5, breakpoints and IntelliSense work?). Not tried on Windows.

## M5 progress

### `kestrel import cmake <build-dir>` (Doc 10 §10.12)

- One File API reader (`pkg/fileapi.hpp`) serves both the vcpkg probe and the import, as Doc 10 asks. It keeps backtraces, so each include, define and option says which CMake command added it.
- If the tree has no reply for our queries (codemodel-v2, cache-v2, cmakeFiles-v1), the import writes the queries and re-runs the `cmake` that configured the tree (`CMAKE_COMMAND` from `CMakeCache.txt`) once.
- Public or private is not in the File API, so it is inferred:
  - A value whose backtrace is `target_link_libraries` was inherited from another target; every other value is the target's own.
  - An own value of a library is public when some target that depends on it inherited the same value.
  - A dependency edge is public when a target inherited a public value of a library that it reaches only through that edge.
  - Inherited values that no project library explains came from INTERFACE or IMPORTED targets, which CMake 3.28's codemodel does not list. They stay on the target with a TODO, except that defines and options are dropped (with a TODO) when the target links vcpkg packages, whose usage brings them back.
- Dependencies are the minimal set: the File API lists transitive link dependencies, so a dependency reachable through another one is left out. Dependencies on programs (`add_dependencies`) become TODOs, since Kestrel links only libraries.
- Sources are explicit lists, collapsed to `dir/**/*.ext` or `dir/*.ext` only when `expandGlob` gives exactly the compiled files of that folder (headers and other non-compiled sources are dropped; Kestrel finds headers through depfiles).
- Per-configuration values (`$<CONFIG:...>`) become `[[target.x.when]] cfg = 'config = "..."'` blocks; this needs a multi-config tree. A single-config tree gets a TODO. Configurations other than Debug and Release become `[configs.<name>] inherits = "release"`; then every CMake configuration is declared, in CMake's order, so CMake's first configuration stays the default.
- vcpkg: a library on a link line that a port installed (from `vcpkg_installed/vcpkg/info/*.list`) becomes `packages = ["port"]`, and the port goes to `[dependencies]`. With a project `vcpkg.json`, the draft keeps it in charge (`[vcpkg] manifest = "user"`). Packages found outside vcpkg (`Find*.cmake` / `*Config.cmake` in cmakeFiles-v1) are mapped through a small port-hints table, with a TODO.
- Tests come from the generated `CTestTestfile.cmake` files (they name the program even before it is built, unlike `ctest --show-only`). One test per program becomes `type = "test"` with `test.args`, `test.labels`, `test.timeout` and `test.working_dir`; tests that run scripts are a TODO.
- Values without a backtrace are CMake's own, or come from `add_definitions`, `CMAKE_<LANG>_FLAGS` set in a `CMakeLists.txt`, or DEFINE_SYMBOL (`<target>_EXPORTS`). The import keeps them, except `CMAKE_INTDIR`, a `<target>_EXPORTS` that no file mentions, flags that the cache has in `CMAKE_<LANG>_FLAGS[_<CONFIG>]`, and flags for settings Kestrel makes itself (debug information, runtime, LTO).
- An optimized CMake configuration keeps its `-O3` (`optimize = "max"`) and its lack of `-g` (`debug_info = "none"`). `[configs.debug]` is then declared first, so that it stays the default.
- `cxx_std` is the newest standard a target was really compiled with. Without a `-std` flag that is the compiler's default (`CMAKE_CXX_STANDARD_COMPUTED_DEFAULT`), not Kestrel's C++20, whose standard headers made re2 compile 30% slower.
- `c_std` is left out when CMake used `-std=gnu..` for C: `c_std` means strict C, which hides `strdup` or `M_PI`.
- Tried on 38 C and C++ libraries from Ubuntu's source packages (GCC, Linux): see the pull request "import cmake: draft manifests that build for real projects".
- TODOs (in the TOML as comments): custom targets, `configure_file` inputs, generated sources and headers (used from the CMake build tree), per-source flags, MODULE/INTERFACE libraries, PCH, renamed targets, values that hard-code this machine's folders, platform conditions.
- `tools/check_layering.py` now flags TODO only in code comments; `import` has TODO in string literals as output text.
- Checked on Kestrel's own CMakeLists.txt (33 targets): the draft builds everything except ninja's browse.cc (its generated header is a TODO), and `kestrel test` passes 15 of 15. `tests/integration/import_test.py` covers a multi-config project and a vcpkg-toolchain project with an overlay port; the unit tests cover the inference on File API models built in memory.

### Kestrel's own cache: `[cache] backend = "kestrel"` (Doc 7)

- A local store in `src/cache` (layer 6): `cas/` blobs named by BLAKE3 digest and verified on every read, `ac/` action results, `mf/` manifests of the two-level compile keys. It lives in `KESTREL_CACHE_DIR` or `<user cache dir>/cache/v1`. A blob is written before the result that names it. Writes are atomic renames. A damaged blob is deleted when read, and replaced when stored again.
- With the Ninja executor, every cacheable action runs through a wrapper, `kestrel __cache` (Doc 7 §7.11 "wrapper (Ninja v1)"). The wrapper also does the early-cutoff mtime preservation of `__preserve-mtime`.
  - Compiles use two-level keys. K1 covers the schema, the action identity (toolchain fingerprint, argv, environment, paths, working folder) and the content of declared inputs. K2 adds the headers from the depfile or `/showIncludes`. A dependency is recorded with the search folder that resolved it. A candidate set is rejected when a file of the same name now exists in an earlier folder. The sources' own folders count as the first folders, because quoted includes look there first; the rebuild oracle caught that case.
  - Archives (thin ones too: they hold paths relative to themselves) and links use one key over every declared input. The inputs are listed in `out/<cfg>/cache-spec/<id>.txt`, written with build.ninja, so command lines stay short.
- Not cached (Doc 7 §7.1): MSVC module interfaces, `/Zi` and `/ZI` compiles (shared PDB), and links that write an `.ilk` or use `/DEBUG:FASTLINK`. MSVC Debug links are therefore not cached; /Z7 compiles are.
- Failed actions are never stored. A compile is not stored when one of its headers was written within 100 ms of its start (it may have changed while the compiler read it), when a source no longer has the content its key was made from, or when a file it read uses `__DATE__`, `__TIME__` or `__TIMESTAMP__`.
- Absolute mode by default, as Doc 7 makes the local default: the identity contains the project root, so two checkouts don't share entries. Portable mode is below.
- Blobs are zstd-compressed (vendored zstd 1.5.6, `third_party/zstd`, no asm, single-threaded): one codec byte (0 raw, 1 zstd level 1 above 4 KiB when smaller), since schema `kestrel-cache-2`. GCC debug objects of the synthetic project: 8.4 MB of objects, 2.5 MB in the cache (3.4x). The decoder refuses a frame whose stated size exceeds what its blocks can hold (`ZSTD_decompressBound`; the fuzzer found the unbounded allocation). Remote blobs are addressed by their uncompressed content.
- GC: LRU by AC/manifest mtime (refreshed on every hit), then mark and sweep of unnamed blobs older than an hour. After a build that stored something, at most once an hour (`gc.stamp`). The quota is `KESTREL_CACHE_MAX_SIZE`, default 10G.
- The sampling verifier (Doc 7 §7.5) rebuilds 1% of local hits and 5% of remote hits and compares (COFF timestamps ignored); `KESTREL_CACHE_VERIFY=<rate>` sets both (0 turns it off). PCH outputs are never verified (not byte-reproducible). A mismatch is reported in the build summary and quarantines the step's rule class (the tool's file name and the output's extension, e.g. `g++ -> .o`): later steps of that class run without the cache (`Q` in cache-status.txt). Both copies are kept in `<cache>/quarantine/<id>/` and listed by `kestrel cache`; `cache clear` lifts it. Deviations: the rule is re-run in the foreground, not in the background, and there is no `cache.verify_rate` manifest key (the environment variable only).
- Each wrapper appends a line to `out/<cfg>/cache.log`. After the build, kestrel prints `cache: N hits, M stored` and empties the log. `kestrel cache [stats|gc|clear]` manages the store.
- `[cache] backend = "kestrel"` with `program`, or with a `remote` that is not http(s), is E0110.
- Tests:
  - unit tests in `tests/unit/cache` (store, corruption, manifests, GC, depfile and /showIncludes parsing, search order) and `ninja_test` (command lines, policy, graph.bin);
  - `features_test.py test_own_cache` (clean rebuild = all hits, shadowing header, poisoned blobs, failed compile, verifier, `kestrel cache`);
  - ctest `oracle.small.cache`: the oracle with `--cache`; each clean reference build gets an empty cache. Seeds 41–45 on both corpora: zero divergences.
- Linux numbers: generated project, 212 steps, -j4, Release kestrel.
  - Cold build with the cache: 19.3 s; without the cache: 19.3–19.7 s.
  - Clean rebuild from the cache: 0.59 s.

### Restoring before Ninja starts (Doc 19 P5)

- `exec::restoreFromCache` (`src/exec/restore.cpp`) runs inside kestrel between the pre-pass and Ninja. It walks the needed steps in dependency order on a thread pool, finds the out-of-date ones by Ninja's own rules (outputs, `.ninja_log`, `.ninja_deps`, `.ninja_mtimes`), looks them up with the wrapper's code (`cache_step.hpp`), restores hits and appends what Ninja would have recorded to `.ninja_log` and `.ninja_deps`. An all-hit build then starts no process per step.
- Ninja stays the judge: a step this phase skips or misjudges runs through the `__cache` wrapper as before. A miss blocks every step that needs it. The logged time of a restored step is the build's start, or the newest input this phase wrote, so a source saved meanwhile is still newer.
- Only with the vendored Ninja, whose log formats are known. A damaged `.ninja_deps` or an unknown log version turns the phase off for that build.
- Remote lookups use up to 64 threads, each with one kept-alive connection. Keys the remote lacked go to `out/<cfg>/remote-misses.txt`, so the wrappers of the same build do not ask again. `kestrel fetch` is the same phase without writing outputs.
- Outputs whose encoded form is at most 8 KiB live in the action result (local), and at most 32 KiB in `OutputFile.contents` (remote): fewer files to open, fewer requests. bazel-remote sends other blobs zstd-compressed. HTTPS uses the system's libcurl when it is installed, else the `curl` program.
- Cache entries and restored outputs are written without fsync: entries are checked on every read. After a power cut an output can be empty although Ninja's log lists it, as with any compiler's output.
- Linux numbers (4 cores, GCC, Debug, verifier off): see `bench/README.md`.

### Shared remote for the own cache (Doc 7 §7.6)

- `remote = "http(s)://host[:port][/prefix]"` speaks the bazel-remote HTTP protocol: `GET/PUT <prefix>/cas/<sha256>` and `<prefix>/ac/<key>`, where the AC value is a REAPI `ActionResult` protobuf (output files only). bazel-remote and REAPI servers with an HTTP endpoint work. gRPC REAPI is left for later (it needs a gRPC/HTTP2 stack; Doc 7 lists it as optional).
- Remote blobs are addressed by SHA-256 (the protocol's digest), local blobs by BLAKE3. A pulled blob is checked against its SHA-256 and size before it enters the local store.
- Two-level compile keys reach the remote as an extra AC entry: the manifest is stored under `H("kestrel-manifest", K1)` as a blob, so the remote needs no new endpoint.
- Lookup order: local, then remote. A remote hit is copied into the local store. Who writes follows `[cache] mode` and `KESTREL_CACHE_MODE` as for sccache: `auto` writes on CI only. Developers never upload.
- `KESTREL_CACHE_TOKEN` is sent as a bearer token. Credentials in the URL are rejected.
- A transport error, 5xx, 401 or 403 marks the remote down for 60 s (`<cache>/remote-down`), so a dead server costs one timeout, not one per step. The summary says `remote unreachable for N steps`.
- HTTP client: `platform/http` with WinHTTP on Windows (https included) and plain sockets on POSIX; https on POSIX goes through the `curl` program.
- Tests: SHA-256 vectors, protobuf round trip and URL parsing in `tests/unit/cache`; `features_test.py test_own_cache_remote` runs a local test server (`tests/integration/http_cache_server.py`) for CI upload, developer download, read-only developers, a wrong token, corrupt remote blobs and a stopped server.

## M6 progress

### Fuzzing with real coverage (Doc 12 M6 hardening)

- Until now `KESTREL_FUZZ=ON` instrumented only the fuzz drivers, not the modules they call, so libFuzzer had almost no coverage feedback. The option now lives in the root CMakeLists and adds `-fsanitize=fuzzer-no-link,address,undefined` to every module (the cache fuzzer went from 370 to 2,891 covered edges).
- New target `fuzz_cache` (`tests/fuzz/cache_fuzz.cpp`): cache action results and manifests, remote ActionResult protobufs, depfiles, `/showIncludes`, cache spec files, sizes, cache URLs and graph.bin. The fuzzer appends graph.bin's checksum itself so the body reader is reached. Every entry format must round-trip.
- Found: toml++ 3.4.0's `is_non_ascii_horizontal_whitespace` reached `TOML_UNREACHABLE` for most non-ASCII characters outside strings (e.g. `name = "x" é`), which is undefined behaviour in a release build. Patched with the 3.5 version of the function (noted in `third_party/tomlplusplus/VERSION.txt`); regression case `invalid/33-non-ascii`.
- After the fix, 150 s × 4 workers of each fuzzer (manifest, cfg, pkg, ninja_deps, cache) found nothing more.

### Release packaging (Doc 12 M6, Doc 17 Q12)

- `cmake --install` gives the release layout: `bin/kestrel`, `bin/ninja` (installed from the root CMakeLists, because `third_party/ninja` is `EXCLUDE_FROM_ALL` and that drops its own install rules), `LICENSE`, `README.md`, and `licenses/` with the notices of ninja, BLAKE3 and toml++.
- `tools/package.py` strips, zips and hashes it. The zip is reproducible: sorted entries and a fixed timestamp. The version is read from the packaged `kestrel --version`. On Windows it also writes `kestrel.json` (scoop, with `checkver`/`autoupdate` against GitHub releases) and `winget/manifests/t/TurtolBwoah/Kestrel/<version>/` (manifest schema 1.6, a zip with a nested portable `kestrel.exe`). The templates are in `tools/packaging/`.
- winget's portable installs start `kestrel.exe` through a symlink, so `findNinja` now also looks next to the resolved path.
- `.github/workflows/release.yml`: on a `v*` tag, Windows and Linux packages go to a draft release (never published automatically). The manifests still have to be submitted to the scoop bucket and winget-pkgs by hand. Not run yet (Actions are blocked by billing).
- Test: ctest `integration.package` (layout, reproducibility, `.sha256`, the unzipped kestrel uses its own ninja directly and through a symlink, manifest contents).
- Still open in M6: the MSI/code signing question stays as Doc 17 Q12 decided (zip only); Linux packages beyond the zip (deb/rpm) are not planned.

### JSON Schema of format 1 (Doc 10 §10.1, Doc 11)

- `schemas/kestrel-1.schema.json` (draft-07, which Taplo supports): every table, key, type and enum the parser accepts, `x-` extension keys, and `=key` replacement lists in `[[when]]`. Keys reserved for later formats (`modules`, `pools`, `lto`...) are left out, so editors flag them.
- It is shipped in release zips (`schemas/`).
- Semantic rules (references, cfg syntax, path checks, E0108 combinations) stay in the parser; the schema is for completion and early feedback only.
- ctest `manifest.schema`: valid conformance cases and the repository's manifests pass; invalid cases whose errors are only E0101/E0102/E0103 fail; the parser's key lists (`k*Keys` in manifest.cpp) and the schema's property names must be the same set. A new key fails the test until the schema has it.

### `std_pch = true` (Doc 18 L6, roadmap M5)

- A target with `std_pch = true` gets a precompiled header made of the standard library headers its C++ sources include (`#include <vector>` etc., C++23 list, `<cxxx>` included, `<xxx.h>` not). It uses the `pch` machinery: the generated `kestrel_pch.hxx` lists the headers, a `PCH std (<target>)` step builds it, and every C++ compile force-includes it. No source changes. `pch_reuse_from` can name a `std_pch` target.
- The header set is scanned when the graph is planned (adding or removing a source, or a manifest edit). A standard include added to an existing file later only misses the speedup until the next plan; the file still includes what it uses.
- Deviation from Doc 18: the PCH is per project build folder, not shared machine-wide per toolchain and flags (PCHs are path-bound; the own cache stores them per machine, see "M6 progress").
- Shared std PCH (found with the flame graph of Kestrel's own build, where 26 per-target std PCHs took 37 s of 3m49s of compile work): targets with `std_pch` whose PCH compile command is the same, apart from include folders and defines that are not reserved names (not `_X`/`__x`, not `NDEBUG`), share one PCH of the union of their headers in `out/<cfg>/pch/std-<key>/`. The PCH is compiled without include folders and with only the reserved defines; GCC (`-Winvalid-pch` shows `!`) and Clang accept the extra `-I`/`-D` of each user. A target whose include folders contain a file named like one of its standard headers keeps its own PCH. Union headers are force-included into every user, so a source may compile without including a standard header it uses (it still fails without `std_pch`). The step is "PCH std (<first user> +N)".
- `std_pch` is allowed in `[[when]]` blocks (scalar, E0420 on conflict; E0425 also checks the blocks).
- Kestrel's own `kestrel.toml` sets `std_pch = true` on every module and test: Clang 18 + libc++, debug, -j4: full build 69.6 s → 50.6 s, compile work 4m16s → 3m00s.
- `std_pch` with `pch` or `pch_reuse_from` is E0425; inside `[[when]]` it is E0004 like `pch`.
- `kestrel check --std-pch` lists `#define`, `#undef` and `#pragma pack` lines that come before a source's last standard include (e.g. `_USE_MATH_DEFINES` before `<cmath>`, `NOMINMAX`), which the force-included header would bypass. It exits 1 when it finds any. It reads directives only; `#if` is not evaluated.
- `[defaults] std_pch = true` turns it on for every target without `pch`, `pch_reuse_from`, `import_std` or its own `std_pch`. It skips sources that define or undefine a macro the standard headers read (`definesLibraryMacro`), themselves or through a project header, and projects with fewer than 4 C++ sources. It is not on by default: the extra declarations can clash with global names, or change an overload.
- The scan follows includes into headers in the project's include folders. `<execution>` (libstdc++ then needs TBB) and `<strstream>` are never precompiled, and every line of the wrapper is guarded by `__has_include`, since `#if` is not evaluated.
- With Clang 11 or later every PCH is built with `-fpch-instantiate-templates`, as CMake does. Measured with Kestrel Clang 23, debug, CPU time of 20 compiles that use the PCH: headers of project headers and this flag together -28% (abseil) and -25% (re2).
- Identical compiles are shared: a source that several targets compile with the same command (apart from the object's name) and the same generated headers gets one action; the object lives in the first target's folder. `import cmake` drops CMake's automatic `<target>_EXPORTS` define when no file mentions it, so a static and a shared library of the same sources share their objects on Linux (rocksdb: 693 compiles became 359).
- Tests: `tests/unit/model/std_headers_test.cpp`, `features_test.py test_std_pch`, conformance `valid/21` and `invalid/34-std-pch-errors`.
- Linux GCC 13, Debug, -j4: a generated target of 41 files that each include 10 common standard headers (`<format>`, `<ranges>`, `<map>`...) builds clean in 12.5–13.1 s with `std_pch`, against 16.0–16.8 s without (about 22% less). Compile time that is template instantiation, not parsing, stays.

### `import_std = true` (Doc 18 L7)

- A target with `import_std = true` may `import std;` in its C++ sources. kestrel builds the standard library module itself and passes it to every C++ compile of the target. Needs `cxx_std = "c++23"` or later (E0426).
- One module per distinct flag set: the key is the module's compile command (target flags without include folders and warnings). Targets with the same flags share `out/<cfg>/std/<key>/std.pcm|.ifc` and its object. On Linux it is always position-independent, so libraries and programs share it. The object holds the module initializer, so it is linked into, or archived with, every target that uses it.
- GCC 15+ and Clang with libstdc++ 15+: `bits/std.cc`; Clang with `-stdlib=libc++` in `compile_options`: libc++'s `std.cppm`. Both are found through `-print-file-name=libstdc++.modules.json` (or `libc++.modules.json`), run with the target's `compile_options`, which can choose another library. One step writes object and BMI (`-fmodule-output=`); importers get `-fmodule-file=std=<bmi>`. GCC reads and writes BMIs where a map file says (`-fmodule-mapper=`).
- MSVC: `%VCToolsInstallDir%\modules\std.ixx`, built with `/interface /ifcOutput`; importers get `/reference std=<ifc>`. clang-cl 20+ builds the same `std.ixx` with Clang's options.
- The module step is a `Pch`-kind action: cached like a precompiled header with Clang, never with MSVC, not in `compile_commands.json`. Importers list the BMI as an input, so a rebuilt module recompiles them, and with the own cache its content is part of their key.
- Deviation from Doc 18: per project build folder, not shared machine-wide. `std.compat` is not provided.
- Tests: `features_test.py test_import_std` (shared module, program output, no-op, an edit does not rebuild the module; every compiler found that has the module), conformance `valid/21` and `invalid/34`.

### C++20 modules (D7, Doc 5 §5.3)

- **No scan steps, no dyndep.** `model/modules.cpp` reads the module declaration and the imports of each source in-process while planning. C++20 makes that possible without a preprocessor: both stand on lines of their own and cannot come from macros. `#if` is not evaluated, so the imports of all branches count. That can only add edges; a missed import fails to compile, because compilers get the modules by name, and never builds with an old BMI.
- Only targets with module files, or that depend on a target with module files, are read, so other projects pay nothing. The scan of every such source is stored in the graph. When the pre-pass sees that one changed, `kestrel build` scans it again and replans if its module lines differ (`modulesOutdated`).
- One step writes the object and the BMI, as two outputs that each keep their mtime when their bytes stay the same. An importer gets the BMIs of all its direct and indirect imports as options and as inputs.
- **Comment edits** in an interface are cut off in the pre-pass with GCC and Clang. A Clang importer takes debug line numbers from the text of the interface's source, so with a kept BMI and a changed source they were silently wrong. `-Xclang -fmodules-embed-all-files` (Clang 17+) puts the text into the BMI: 10% larger, about 0.1 s more per interface. Not with MSVC and clang-cl before 21: there an interface's BMI and every importer's object hold the source's SHA-256, which would have to follow (`checksums.hpp`). In an `.ifc` it stands as 32 raw bytes in the table `.msvc.trait.file-hash` (file, SHA-256, 3), also in the `.ifc` of a module that imports it; `.msvc.trait.file-boundary` (file, 0, lines + 1) has the line count; bytes 4 to 35 are the SHA-256 of everything after them.
- GCC gets a map file per compile, next to the object. Clang and MSVC take the BMIs on the command line, which on Windows is too long from some 300 imported modules on (`shortcut:` in `detail/clang_modules.hpp`).
- Not supported: header units, modules in generated sources, `std.compat`. Sources that take part in modules use no precompiled header and are not put into unity chunks.
- GCC 13 loses some exported names, so the tests start at GCC 14.
- Tests: `modules_test.cpp` (the scanner), `features_test.py test_modules`, and the rebuild oracle with `--modules` (`oracle.modules`, `oracle.modules.clang` or `.clang-cl`).

### Portable cache keys: `[cache] portable` (Doc 7 §7.6, spike S6 Linux part)

- Spike S6, Linux half: the same sources in `/tmp/s6/a/checkout-one` and `/tmp/s6/b/other/path`, built with `-g -ffile-prefix-map=<root>=.`, give bitwise-identical objects and executables with GCC 13 and Clang 18. `__FILE__` becomes `./src/m.cpp` (GCC) or `src/m.cpp` (Clang). The depfiles still name absolute paths. The MSVC half is below.
- `portable = true|false` in `[cache]` (kestrel backend only, else E0110). The default is on when `remote` is set, because a CI-filled remote is useless to checkouts at other paths. With GCC/Clang:
  - every compile gets `-ffile-prefix-map=<root>=.`;
  - action identities replace the root with `$SRC` in argv, response files, environment and paths, and response files are named by their mapped content;
  - the wrapper (`__cache --portable`) records dependency paths with `$SRC` and stores depfiles with `$SRC`, then writes them back with the local root on restore, so Ninja's deps log names this checkout's headers.
- clang-cl: an explicit `portable = true` is E3006 (Doc 7: refuse, never fall back silently). A remote without `portable` gives warning W0302 and keeps absolute keys.
- Paths outside the root (system headers, vcpkg's installed tree, the compiler) stay absolute. Two machines share entries only when those match too, which is the usual case for CI images and developer machines set up the same way. Named roots for `$VCPKG` etc. are not done yet.
- Debugging: the debug info names sources relative to the build's working folder (the project root), so gdb/lldb find them when started from the root (or with `directory`/`settings set target.source-map`).
- `kestrel explain --cache` counts the steps per cache policy (cached by sources and headers, cached by declared inputs, or not cached and why: PCH/module, `/Zi`, incremental link, step kind), says whether keys are portable, and lists the absolute paths outside the project root that the keys contain (compiler, system and package folders), with how many steps name each. `kestrel explain <file>` adds the same per step (`cache:`, `key:`, `machine:`).
- Tests: `fp_test` (mapRoot), `objects_test`, `features_test.py test_own_cache_portable` (also `explain --cache`) (two checkouts at different paths: 5 of 5 hits, identical program, a header edit in the second checkout still rebuilds; with `portable = false` nothing is shared), `test_pch_elsewhere`, `test_warm`, conformance `valid/23` and `invalid/31`.

MSVC (spike S6, cl 19.44 and 19.52 on GitHub's Windows machines; code in `exec/objects.hpp`):

- `/pathmap` does nothing without `/experimental:deterministic`. `/d1trimfile:<root>/` alone makes `__FILE__` and the source names in the debug info relative. What still differs between two folders: the object's own path (`S_OBJNAME`), build info strings (command line, working folder) and `.chks64`, none of which matters to a debugger.
- link.exe has no way to say where the sources are (lld-link's `/pdbsourcepath`), so objects on the disk have absolute names again: a longer string table is put at the end of the section, and the section at the end of the file. The cache keeps the relative form. A link therefore sees other bytes in every folder, and is not shared (debug links are incremental and never were).
- A `.pch` of the project's own headers cannot be used in another folder: `#pragma once` goes by path, so headers are read twice (C2011). Each folder makes its own when it first compiles something. The header's object and what is compiled with it do fit other folders, after four changes: the symbol that makes the linker take the header's object out of a library is named after the object's path (LNK2011 in another folder; without it, `/Yl-`, the object stays in the library and the debug info is lost) and gets another name; the type signature, which is new in every build, becomes a part of the header's key (LNK4206 and no debug info otherwise); the first type record, which names the header's object by absolute path, gets this folder's; and so does the object's own name (`S_OBJNAME`), by which the linker finds the header's object in a library (LNK4206 again).
- With portable keys, what uses an MSVC precompiled header is therefore keyed by what the header was built from, as with GCC and Clang. The result of its step is stored twice: complete for this folder, and without the `.pch` for all.
- cl's messages and `/showIncludes` lists are stored with `$SRC` for the root.
- The sampling verifier compares code, data, relocations and symbols, and leaves out debug info: an object made elsewhere names that folder there.

### Own cache: precompiled headers

- GCC/Clang PCH steps are cached by the own cache. A `.gch`/`.pch` embeds absolute paths, so with portable keys its entry also depends on the project folder, and the file never goes to the remote.
- MSVC and clang-cl `/Yc` steps are cached too (local store only), the `.pch` and its `.obj` as one entry. What uses such a PCH is keyed by the `.pch`'s bytes, unlike with GCC and Clang. Measured with cl 19.4x on GitHub's windows-2022:
  - A restored `.pch` works after a delete, with every header rewritten, and on another machine with the same image; the objects made with it are byte-identical (with `/Brepro`).
  - Two builds of one PCH had different bytes in every run. Without `/Brepro` (Debug's default) they also have different type signatures: objects made with one build and linked with the other's `.obj` lose their debug info (LNK4206). Keying by source would allow exactly that after the PCH's entry was evicted.
  - With `/Brepro` the objects and the PCH's `.obj` are equal between builds; only a few stray bytes of the `.pch` differ. clang-cl's PCH is byte-reproducible with `-fno-pch-timestamp`.
  - Without portable keys only. With them see above; the `.pch` never goes to a remote.
- A PCH's bytes differ from build to build, so the steps that use one are keyed by what it was built from: the key of its own step, kept in `<pch>.key` with the file's size and mtime. They therefore hit in other checkouts and after a rebuild of the PCH, although the PCH itself does not.
- The remote and the local store also keep that key without the file. The restore phase builds a PCH itself when it finds its key there, because everything that uses the PCH is then probably cached.
- PCH wrappers and unity chunks include files by absolute path. For portable keys their content is hashed with the root as `$SRC`; the shared `std_pch` folder name is made the same way.
- Clang PCHs are made with `-Xclang -fno-pch-timestamp`. Without it, a header rewritten with the same content (a branch switch and back) made every later compile fail with "file has been modified since the precompiled header was built".

### Per-header cost: `build --time-trace`

- `build --time-trace` (Doc 4 §4.B.6 "optional per-TU header cost"): Clang adds `-ftime-trace`, clang-cl `/clang:-ftime-trace`; each compile writes `<object stem>.json`. GCC and MSVC get a warning and no flag (GCC has no per-header trace; MSVC `/d1reportTime` prints to stdout and is undocumented). The setting is sticky per config (`.kestrel/<config>/time-trace`, part of the graph key) so `report` and plain builds do not re-plan without it; `--time-trace=off` turns it off. While it is on, the own cache and `[cache]` launchers are off (Doc 4: "opt-in, not cached"; the .json is a side output and timings should be real compiles).
- `report` adds "Most expensive headers": inclusive time per header summed over traced compiles, compile count and average (like ClangBuildAnalyzer's list). Headers are named relative to the root, else after the last `/include/`. The flame graph puts each traced file's includes above it, nested as included, plus a `(codegen)` frame for the backend, in a yellow palette; trace times are scaled to the step's wall time. Flame graph widths are now microseconds. Only actions whose command line has `-ftime-trace` are read, so stale .json files are ignored after `--time-trace=off`.

### Error index: `kestrel explain <code>` (Doc 12 M6 error message review)

- Every diagnostic code has an entry in `src/diag/codes.cpp` (title and a few lines on what it means and how to fix it), shown by `kestrel explain E0101` (no project needed, case-insensitive). After a run that reported an indexed error, kestrel ends with "For more about this error, run `kestrel explain <code>`." (the first such code), like rustc.
- `tools/check_codes.py` (ctest `diag.codes`) fails when a code used in src/ (`"E0101"` or `[E0101]` in a string) has no entry, or an entry is unused. Writing the index found E0606 (generator produced no output), which was only in a message string.
- Generated headers: a compile's dependency under the build folder no longer blocks storing it in the own cache because of a fresh mtime (the 100 ms "changed during the compile" guard is for user edits; Ninja orders generated files before their readers and E2101 catches the rest). A first build now stores compiles that include generated headers.
- The features tests set `KESTREL_CACHE_VERIFY=0` (the verifier's default 1% made tests that count runs flaky).

### Shared template instantiations: `kestrel templates` (Doc 19 P9)

- Candidates come from the `InstantiateFunction` events of a traced build. `InstantiateClass` time is ignored: `extern template` never saves instantiating a class definition. Function templates need a signature, which the trace lacks, so it comes from the objects' weak symbols (`nm -C`); clang-cl builds therefore get class templates only.
- Left out: names other files cannot spell (lambdas, unnamed namespaces), library internals (`__x`, `_X`), std class templates without a project type and all std function templates ([namespace.std] forbids both).
- Deviation from Doc 19: no generated header. Every user would have to include it, or it would be force-included with all its types into every file. Instead the `extern template` lines go at the end of the project header through which most of the repeats come (ties: the header with the fewest includers), so files that use the template see them without any change.
- The compiler decides what works: each header is compiled alone (`-fsyntax-only`) with `template <decl>;` lines, dropping the lines that errors lead to until it is clean. This rejects, for example, `std::vector` of a move-only type.
- A header qualifies only if every program that includes it links the target that gets the instantiations; else the link would fail. On Windows, a DLL's headers qualify only when just its own files include them (no exports).
- `--apply` measures before it edits: 6 affected files, evenly spaced by compile time, with and without the edit at the same time (same machine load), best of 3, headers swapped with `-ivfsoverlay`. Comparing the traced times of two builds was tried first and reported 17% less for Kestrel itself, where this measurement finds nothing: the two builds ran under different load.
- Results (Clang 23, 4 cores): a 14-file demo with a heavy class template and a function template takes 26% less compiler CPU in debug and 44% less in release (full rebuilds, 2 runs each). Kestrel itself (75 files share `diag::Error` containers): no measurable gain, nothing changed.
