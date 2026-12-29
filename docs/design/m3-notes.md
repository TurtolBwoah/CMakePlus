# M3 implementation notes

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
- Not yet: a launcher installed earlier on PATH after the last plan is not noticed until something else re-plans. (Windhover's own cache came in M5.)

### Team cache through the launcher: `[cache] remote` (Doc 18 L2, Doc 7 §7.10)

```toml
[cache]
backend = "sccache"
remote = "s3://acme-build-cache/game"   # or gs://, azblob://, redis(s)://, https:// (WebDAV)
mode = "auto"                           # default; or "read-only", "read-write"
```

- The URL becomes the launcher's own variables, set on ninja's environment: `SCCACHE_BUCKET` + `SCCACHE_S3_KEY_PREFIX` (s3), `SCCACHE_GCS_BUCKET`/`_KEY_PREFIX` (gs), `SCCACHE_AZURE_BLOB_CONTAINER`/`_KEY_PREFIX` (azblob), `SCCACHE_REDIS_ENDPOINT`, `SCCACHE_WEBDAV_ENDPOINT`, each with its `*_RW_MODE`. ccache takes `http(s)://`, `redis(s)://` and `file://` as `CCACHE_REMOTE_STORAGE` (with ` read-only` appended when reading only).
- `SCCACHE_BASEDIRS` / `CCACHE_BASEDIR` is the project root, so checkouts at different paths share entries (portable mode proper, Doc 7 §7.6, waits for our own cache and spike S6).
- `mode = "auto"`: read-write on CI (`CI`, `TF_BUILD` or `JENKINS_URL` set, and not `false`/`0`), read-only elsewhere, as in the trust model. `WINDHOVER_CACHE_MODE=read-only|read-write` overrides on one machine. Whether this machine writes is part of the no-op key.
- Credentials and region stay out of the manifest: sccache reads `AWS_*`, `SCCACHE_REGION`, `SCCACHE_ENDPOINT`, `SCCACHE_AZURE_CONNECTION_STRING` and so on from the user's environment as usual. Variables Windhover sets win over the user's.
- The sccache server keeps the storage it started with, so when the variables change (stamp in `out/<cfg>/launcher-env.txt`) Windhover runs `sccache --stop-server` before building; the first compile starts a server with the new settings. The server is per user, so two projects with different remotes restart it when you alternate between them.
- Errors: `remote` without a backend, or `mode` without `remote` (E0108); a URL the backend cannot use (E0110).
- Deviations: no `explain --cache` or hit-rate reporting (use `sccache --show-stats`); `windhover init` does not write the commented `[cache]` section yet (no `init` command yet).

### `wind explain` and `build --explain` (Doc 12 M3, Doc 11 §11.6)

- `explain <path>` accepts a path relative to the current directory or the project root, or a target name (its main output). It plans like `build` (same no-op fast path) and builds nothing.
- Sources show their target and the `sources` pattern with file and line (also inside `[[when]]` blocks). Headers are found in the header lists Ninja recorded during the last build. Outputs show their action, declared inputs and the number of recorded headers.
- The status comes from `ninja -n -d explain` on the relevant outputs, with Ninja's messages rewritten ("X is older than its input Y", "has a different command line than when it was built"). `build --explain` passes `-d explain` through unchanged, which is the "same engine" Doc 11 asks for.
- Deviation: the "why" is Ninja's, so it covers the mtime and command-line checks. Changes found only by windhover's own pre-pass (an input replaced with an older copy, Doc 6 §6.4) are not reported, because `explain` must not touch files. `explain --cache` waits for windhover's own cache.

### Profiler: `trace.json` and `wind report` (Doc 4 §4.B.6, Doc 12 M3)

- New module `profile` (layer 8, depends on `graph`), pure functions only: it reads `.ninja_log` (v5–v7), maps records to graph actions (one step per action even with several outputs), assigns trace lanes, computes the critical path and renders the report.
- After every build that ran steps, `out/<config>/trace.json` is rewritten with the steps of that run (the log is read from its size before the run; if Ninja recompacted it, the trailing records with non-decreasing end times are used). A no-op build keeps the previous trace.
- `wind report` uses the newest record of every output, so its "full build" critical path and per-target times are estimates from mixed runs. It says how many of the graph's actions have a timing.
- `report --pch` (Doc 18 L6 suggest mode): for each target with 3 or more C++ files, the `#include <...>` headers that at least half of them include directly, minus headers found in the target's own `-I`//`/I` folders (project headers change too often). Targets are ranked by their latest compile time, and a ready-to-paste `pch.h` is printed. Ranking uses include counts, or measured parse time when the last build used `--time-trace` (see "M6 progress"; the outermost include of each candidate per compile).
- `build --flamegraph[=<file>]` / `report --flamegraph` (owner request; replaced a first heatmap version the owner did not like): a standalone SVG flame graph, root = all step time, then target, then the source's folders and file (other steps are one frame), widths = latest duration per step. Hover shows time and share, click zooms (embedded script). With the own cache, the build keeps each step's cache status in `out/<config>/cache-status.txt`; `report` prints "cache: N steps restored", trace events get a `cache` arg and flame graph tooltips say "restored from the cache".
- `--log=debug` prints Windhover's own phase times around Ninja (pre-pass, ninja, trace, signatures, E2101 check).
- `pch <target> [--apply]`: shows one target's suggestion; `--apply` writes `<literal folder of the first sources pattern>/pch.h` (or `<target>_pch.h` if taken) and inserts `pch = "..."` right after the `[target.<name>]` line of the declaring manifest, after checking that the edited manifest still parses. It refuses when the target already sets `pch` or `pch_reuse_from`, or when no `[target.<name>]` line exists (dotted or inline definitions).
- Not yet: queue wait per action (needs the native executor), MSVC per-header cost (`/d1reportTime`). Clang per-header cost came later (`build --time-trace`, "M6 progress").

### Early cutoff on unchanged objects (Doc 18 L4, Doc 5 §5.13)

- Every compile runs through `wind __preserve-mtime <obj> -- <compiler...>` under a `compile_restat` rule (`restat = 1`). When the new object equals the old one (byte for byte, or after zeroing the COFF header timestamp that MSVC writes without `/Brepro`), the wrapper puts the old mtime back and Ninja skips the archive and the links that depend on it. A comment or whitespace edit that keeps line numbers (so debug info is the same) now costs only its compiles.
- It is only an optimization: a compiler whose output is not reproducible just means no cutoff. PCH builds are not wrapped (`.gch` files are not reproducible).
- The wrapper is the running binary (`/proc/self/exe` or `GetModuleFileNameW`), not `wind` next to it, so a renamed or staged binary (self-hosting stage 2) works. The no-op key now holds the binary's path as well as its mtime.
- Cost: one extra process per compile and two reads of the object. Gate G1 (native executor) is where that overhead gets measured.
- Not yet: MSVC objects without `/Brepro` may differ in more than the header timestamp; this is untested on real MSVC (CI blocked).

### Precompiled headers (Doc 8 §8.6, Doc 6 §6.6)

- `pch = "path"` on a target, relative to its manifest. windhover writes a wrapper `out/<cfg>/obj/<t>/pch/windhover_pch.hxx` that includes the header, builds it once per target in a `PCH` step, and force-includes it into every C++ compile of the target (C files are left alone), so sources need no `#include "pch.h"`.
- GCC/Clang: the wrapper is compiled with `-x c++-header` to `windhover_pch.hxx.gch`, and users pass `-include <wrapper> -Winvalid-pch` (both compilers look for `<wrapper>.gch` first; clangd ignores a GCC `.gch` with a warning). MSVC: a stub `windhover_pch.cxx` is compiled with `/Yc<wrapper> /Fp<t>.pch /FI<wrapper>`; users get `/Yu<wrapper> /Fp<t>.pch /FI<wrapper>`, and the stub's object is linked into the target and every target that reuses the PCH (it carries the `/Z7` type information).
- `pch_reuse_from = "core"` uses core's PCH when all compile settings match; otherwise E0424 lists what differs. On Linux an optimized executable cannot reuse a library's PCH (`-fPIC` differs; debug builds use it everywhere).
- `pch`, `pch_reuse_from` and `unity_exclude` are not allowed in `[[when]]` blocks yet (E0004).
- PCH caching (own cache), `report --pch` and `std_pch` came later; see below and "M6 progress". With `[cache] backend = "sccache"`, MSVC compiles that use a PCH are not cached by sccache.

### Unity builds (Doc 8 §8.7, Doc 6 §6.6)

- `unity = { enabled = true }` in `[configs.X]` (inherited). Off unless a config enables it. Without `batch`, the project's source count sets it (4, 8 or 16). The machine's cores do not, so object files are the same everywhere.
- Targets with the same sources and settings share chunks, as they share single sources (rocksdb's static and shared library).
- Clashes: vendored Ninja patch 12 lets a chunk that never compiled, or a first link of chunks, fail without stopping the build and leaves the errors in `<output>.unity-failed`. `buildOutputs` then puts the sources that the errors name into `out/<cfg>/unity-unsafe.txt`, plans again and builds the rest, up to every failed chunk's members from the third round on. Isolated sources leave after the split into chunks, so other chunks do not change. A failure after a first success is a real error and is shown. With another Ninja (`WINDHOVER_NINJA`) a clash is an error, as before.
- C++ sources of each target, sorted by path, are cut into chunks: a chunk ends after a path whose hash is 0 mod `batch`, or at `2 × batch` files. Adding a file changes about one chunk (unit-tested: at most two). A chunk of one file compiles the file itself.
- Chunk files are `out/<cfg>/obj/<t>/unity/unity_<hash of first member>.cxx`, written write-if-changed before Ninja runs (no generator step), and include members by absolute path. Members are implicit inputs of the chunk's compile.
- `unity_exclude` globs and C sources always compile on their own. `compile_commands.json` lists each member with the chunk's flags.
- Edit isolation (Doc 18 L5): before each build, unity members modified after their chunk's object was written leave the chunk and compile on their own (the chunk recompiles once), so the next edit of that file recompiles only it. The set is stored in `out/<cfg>/unity-isolated.txt` (reset by `clean`) and is part of the no-op key. When windhover re-plans and git is available, tracked files equal to `HEAD` rejoin their chunk (`git ls-files` minus `git diff --name-only HEAD`). Untracked files, and everything without git, stay isolated until `clean`. Deviation: "modified in the git working tree" only takes effect for files edited since the last build or at a re-plan, so the no-op path never runs git.
- When chunks change, unity files the new plan no longer writes are deleted (found by the oracle: Ninja's `cleandead` only knows build outputs).
- Oracle (M3 acceptance "PCH/unity pass the oracle"): `tests/oracle/unity` is the small corpus plus 36 core sources, PCHs for core and gfx, and unity in debug and release; ctest `oracle.unity` runs the deterministic sequence with two new operators (edit a unity member, edit the PCH header), the nightly job runs random seeds on both corpora. The clean side copies `unity-isolated.txt` (same isolation set, Doc 18 L5), and `.gch`/`.pch` files are compared by presence only because they are not byte-reproducible. Locally: deterministic sequence plus 6 random seeds, zero divergences.
- `check --unity` (Doc 18 §18.6): plans the config twice into `out/check-unity` (unity on, no isolation) and `out/check-single` (unity off), compiles only the unity chunks and then only their members with `ninja -k 0`, and reports each failure with the first compiler lines. Chunk members named in the errors are offered as a `unity_exclude` line. Exit code 1 when something fails. Not yet: comparing the two builds' symbols ("reports differences" beyond compile errors).

### Self-hosting, stage B2 (Doc 11 §11.2)

- `windhover.toml` at the repository root mirrors `CMakeLists.txt`: one static library per module with `public.includes = ["src/<m>/include"]` and `public_deps` along the allowed layering edges, BLAKE3 split into one target per SIMD file (per-file flags do not exist in the format, so `-mavx2` etc. live on separate targets), toml++ as a source-less static target that only carries includes and defines, a source-less `flags` target that gives every module the warning flags, and one `type = "test"` target per unit-test suite.
- The tests find fixtures through `WINDHOVER_SOURCE_DIR`/`WINDHOVER_TEST_TMP`. The manifest has no path variables, so they are defined as expressions (`std::filesystem::current_path()`, `std::filesystem::absolute("out/test-tmp/<m>")`), which works because `wind test` runs tests in the manifest directory.
- Ninja is not built in B2; windhover uses the B0 ninja, `WINDHOVER_NINJA` or PATH.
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
