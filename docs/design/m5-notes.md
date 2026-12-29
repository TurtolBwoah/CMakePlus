# M5 implementation notes

### `wind import cmake <build-dir>` (Doc 10 §10.12)

- One File API reader (`pkg/fileapi.hpp`) serves both the vcpkg probe and the import, as Doc 10 asks. It keeps backtraces, so each include, define and option says which CMake command added it.
- If the tree has no reply for our queries (codemodel-v2, cache-v2, cmakeFiles-v1), the import writes the queries and re-runs the `cmake` that configured the tree (`CMAKE_COMMAND` from `CMakeCache.txt`) once.
- Public or private is not in the File API, so it is inferred:
  - A value whose backtrace is `target_link_libraries` was inherited from another target; every other value is the target's own.
  - An own value of a library is public when some target that depends on it inherited the same value.
  - A dependency edge is public when a target inherited a public value of a library that it reaches only through that edge.
  - Inherited values that no project library explains came from INTERFACE or IMPORTED targets, which CMake 3.28's codemodel does not list. They stay on the target with a TODO, except that defines and options are dropped (with a TODO) when the target links vcpkg packages, whose usage brings them back.
- Dependencies are the minimal set: the File API lists transitive link dependencies, so a dependency reachable through another one is left out. Dependencies on programs (`add_dependencies`) become TODOs, since Windhover links only libraries.
- Sources are explicit lists, collapsed to `dir/**/*.ext` or `dir/*.ext` only when `expandGlob` gives exactly the compiled files of that folder (headers and other non-compiled sources are dropped; Windhover finds headers through depfiles).
- Per-configuration values (`$<CONFIG:...>`) become `[[target.x.when]] cfg = 'config = "..."'` blocks; this needs a multi-config tree. A single-config tree gets a TODO. Configurations other than Debug and Release become `[configs.<name>] inherits = "release"`; then every CMake configuration is declared, in CMake's order, so CMake's first configuration stays the default.
- vcpkg: a library on a link line that a port installed (from `vcpkg_installed/vcpkg/info/*.list`) becomes `packages = ["port"]`, and the port goes to `[dependencies]`. With a project `vcpkg.json`, the draft keeps it in charge (`[vcpkg] manifest = "user"`). Packages found outside vcpkg (`Find*.cmake` / `*Config.cmake` in cmakeFiles-v1) are mapped through a small port-hints table, with a TODO.
- Tests come from the generated `CTestTestfile.cmake` files (they name the program even before it is built, unlike `ctest --show-only`). One test per program becomes `type = "test"` with `test.args`, `test.labels`, `test.timeout` and `test.working_dir`; tests that run scripts are a TODO.
- Values without a backtrace are CMake's own, or come from `add_definitions`, `CMAKE_<LANG>_FLAGS` set in a `CMakeLists.txt`, or DEFINE_SYMBOL (`<target>_EXPORTS`). The import keeps them, except `CMAKE_INTDIR`, a `<target>_EXPORTS` that no file mentions, flags that the cache has in `CMAKE_<LANG>_FLAGS[_<CONFIG>]`, and flags for settings Windhover makes itself (debug information, runtime, LTO).
- An optimized CMake configuration keeps its `-O3` (`optimize = "max"`) and its lack of `-g` (`debug_info = "none"`). `[configs.debug]` is then declared first, so that it stays the default.
- `cxx_std` is the newest standard a target was really compiled with. Without a `-std` flag that is the compiler's default (`CMAKE_CXX_STANDARD_COMPUTED_DEFAULT`), not Windhover's C++20, whose standard headers made re2 compile 30% slower.
- `c_std` is left out when CMake used `-std=gnu..` for C: `c_std` means strict C, which hides `strdup` or `M_PI`.
- Tried on 38 C and C++ libraries from Ubuntu's source packages (GCC, Linux): see the pull request "import cmake: draft manifests that build for real projects".
- TODOs (in the TOML as comments): custom targets, `configure_file` inputs, generated sources and headers (used from the CMake build tree), per-source flags, MODULE/INTERFACE libraries, PCH, renamed targets, values that hard-code this machine's folders, platform conditions.
- `tools/check_layering.py` now flags TODO only in code comments; `import` has TODO in string literals as output text.
- Checked on Windhover's own CMakeLists.txt (33 targets): the draft builds everything except ninja's browse.cc (its generated header is a TODO), and `wind test` passes 15 of 15. `tests/integration/import_test.py` covers a multi-config project and a vcpkg-toolchain project with an overlay port; the unit tests cover the inference on File API models built in memory.

### Windhover's own cache: `[cache] backend = "windhover"` (Doc 7)

- A local store in `src/cache` (layer 6): `cas/` blobs named by BLAKE3 digest and verified on every read, `ac/` action results, `mf/` manifests of the two-level compile keys. It lives in `WINDHOVER_CACHE_DIR` or `<user cache dir>/cache/v1`. A blob is written before the result that names it. Writes are atomic renames. A damaged blob is deleted when read, and replaced when stored again.
- With the Ninja executor, every cacheable action runs through a wrapper, `wind __cache` (Doc 7 §7.11 "wrapper (Ninja v1)"). The wrapper also does the early-cutoff mtime preservation of `__preserve-mtime`.
  - Compiles use two-level keys. K1 covers the schema, the action identity (toolchain fingerprint, argv, environment, paths, working folder) and the content of declared inputs. K2 adds the headers from the depfile or `/showIncludes`. A dependency is recorded with the search folder that resolved it. A candidate set is rejected when a file of the same name now exists in an earlier folder. The sources' own folders count as the first folders, because quoted includes look there first; the rebuild oracle caught that case.
  - Archives (thin ones too: they hold paths relative to themselves) and links use one key over every declared input. The inputs are listed in `out/<cfg>/cache-spec/<id>.txt`, written with build.ninja, so command lines stay short.
- Not cached (Doc 7 §7.1): MSVC module interfaces, `/Zi` and `/ZI` compiles (shared PDB), and links that write an `.ilk` or use `/DEBUG:FASTLINK`. MSVC Debug links are therefore not cached; /Z7 compiles are.
- Failed actions are never stored. A compile is not stored when one of its headers was written within 100 ms of its start (it may have changed while the compiler read it), when a source no longer has the content its key was made from, or when a file it read uses `__DATE__`, `__TIME__` or `__TIMESTAMP__`.
- Absolute mode by default, as Doc 7 makes the local default: the identity contains the project root, so two checkouts don't share entries. Portable mode is below.
- Blobs are zstd-compressed (vendored zstd 1.5.6, `third_party/zstd`, no asm, single-threaded): one codec byte (0 raw, 1 zstd level 1 above 4 KiB when smaller), since schema `windhover-cache-2`. GCC debug objects of the synthetic project: 8.4 MB of objects, 2.5 MB in the cache (3.4x). The decoder refuses a frame whose stated size exceeds what its blocks can hold (`ZSTD_decompressBound`; the fuzzer found the unbounded allocation). Remote blobs are addressed by their uncompressed content.
- GC: LRU by AC/manifest mtime (refreshed on every hit), then mark and sweep of unnamed blobs older than an hour. After a build that stored something, at most once an hour (`gc.stamp`). The quota is `WINDHOVER_CACHE_MAX_SIZE`, default 10G.
- The sampling verifier (Doc 7 §7.5) rebuilds 1% of local hits and 5% of remote hits and compares (COFF timestamps ignored); `WINDHOVER_CACHE_VERIFY=<rate>` sets both (0 turns it off). PCH outputs are never verified (not byte-reproducible). A mismatch is reported in the build summary and quarantines the step's rule class (the tool's file name and the output's extension, e.g. `g++ -> .o`): later steps of that class run without the cache (`Q` in cache-status.txt). Both copies are kept in `<cache>/quarantine/<id>/` and listed by `wind cache`; `cache clear` lifts it. Deviations: the rule is re-run in the foreground, not in the background, and there is no `cache.verify_rate` manifest key (the environment variable only).
- Each wrapper appends a line to `out/<cfg>/cache.log`. After the build, windhover prints `cache: N hits, M stored` and empties the log. `wind cache [stats|gc|clear]` manages the store.
- `[cache] backend = "windhover"` with `program`, or with a `remote` that is not http(s), is E0110.
- Tests:
  - unit tests in `tests/unit/cache` (store, corruption, manifests, GC, depfile and /showIncludes parsing, search order) and `ninja_test` (command lines, policy, graph.bin);
  - `features_test.py test_own_cache` (clean rebuild = all hits, shadowing header, poisoned blobs, failed compile, verifier, `wind cache`);
  - ctest `oracle.small.cache`: the oracle with `--cache`; each clean reference build gets an empty cache. Seeds 41–45 on both corpora: zero divergences.
- Linux numbers: generated project, 212 steps, -j4, Release windhover.
  - Cold build with the cache: 19.3 s; without the cache: 19.3–19.7 s.
  - Clean rebuild from the cache: 0.59 s.

### Restoring before Ninja starts (Doc 19 P5)

- `exec::restoreFromCache` (`src/exec/restore.cpp`) runs inside windhover between the pre-pass and Ninja. It walks the needed steps in dependency order on a thread pool, finds the out-of-date ones by Ninja's own rules (outputs, `.ninja_log`, `.ninja_deps`, `.ninja_mtimes`), looks them up with the wrapper's code (`cache_step.hpp`), restores hits and appends what Ninja would have recorded to `.ninja_log` and `.ninja_deps`. An all-hit build then starts no process per step.
- Ninja stays the judge: a step this phase skips or misjudges runs through the `__cache` wrapper as before. A miss blocks every step that needs it. The logged time of a restored step is the build's start, or the newest input this phase wrote, so a source saved meanwhile is still newer.
- Only with the vendored Ninja, whose log formats are known. A damaged `.ninja_deps` or an unknown log version turns the phase off for that build.
- Remote lookups use up to 64 threads, each with one kept-alive connection. Keys the remote lacked go to `out/<cfg>/remote-misses.txt`, so the wrappers of the same build do not ask again. `wind fetch` is the same phase without writing outputs.
- Outputs whose encoded form is at most 8 KiB live in the action result (local), and at most 32 KiB in `OutputFile.contents` (remote): fewer files to open, fewer requests. bazel-remote sends other blobs zstd-compressed. HTTPS uses the system's libcurl when it is installed, else the `curl` program.
- Cache entries and restored outputs are written without fsync: entries are checked on every read. After a power cut an output can be empty although Ninja's log lists it, as with any compiler's output.
- Linux numbers (4 cores, GCC, Debug, verifier off): see `bench/measurements.md`.

### Shared remote for the own cache (Doc 7 §7.6)

- `remote = "http(s)://host[:port][/prefix]"` speaks the bazel-remote HTTP protocol: `GET/PUT <prefix>/cas/<sha256>` and `<prefix>/ac/<key>`, where the AC value is a REAPI `ActionResult` protobuf (output files only). bazel-remote and REAPI servers with an HTTP endpoint work. gRPC REAPI is left for later (it needs a gRPC/HTTP2 stack; Doc 7 lists it as optional).
- Remote blobs are addressed by SHA-256 (the protocol's digest), local blobs by BLAKE3. A pulled blob is checked against its SHA-256 and size before it enters the local store.
- Two-level compile keys reach the remote as an extra AC entry: the manifest is stored under `H("windhover-manifest", K1)` as a blob, so the remote needs no new endpoint.
- Lookup order: local, then remote. A remote hit is copied into the local store. Who writes follows `[cache] mode` and `WINDHOVER_CACHE_MODE` as for sccache: `auto` writes on CI only. Developers never upload.
- `WINDHOVER_CACHE_TOKEN` is sent as a bearer token. Credentials in the URL are rejected.
- A transport error, 5xx, 401 or 403 marks the remote down for 60 s (`<cache>/remote-down`), so a dead server costs one timeout, not one per step. The summary says `remote unreachable for N steps`.
- HTTP client: `platform/http` with WinHTTP on Windows (https included) and plain sockets on POSIX; https on POSIX goes through the `curl` program.
- Tests: SHA-256 vectors, protobuf round trip and URL parsing in `tests/unit/cache`; `features_test.py test_own_cache_remote` runs a local test server (`tests/integration/http_cache_server.py`) for CI upload, developer download, read-only developers, a wrong token, corrupt remote blobs and a stopped server.
