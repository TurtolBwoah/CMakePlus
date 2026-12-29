# 5. Build Graph and Scheduler Design

This is the design for the **native engine**. In v1 the same graph is executed by Ninja (decision D1). §5.13 maps every mechanism to its Ninja equivalent and states which guarantees weaken under Ninja. The graph model, identity rules and validation are ours in both cases.

## 5.1 Graph model

**Bipartite DAG:** `Artifact` nodes (files) and `Action` nodes (commands). An artifact has at most one producer. An action has zero or more inputs and at least one output; a pure side-effect action gets a stamp output. Data layout: Doc 4 §4.A.1.

### Action kinds

| Kind | Inputs | Outputs | Cacheable | Notes |
|---|---|---|---|---|
| `Compile` | source; implicit: PCH, response file; order-only: generated headers of the target and its public deps | `.obj`, depinfo JSON, optional per-object PDB | Yes (with `/Z7` or per-object `/Fd`) | Discovered headers are added after the run (§5.2) |
| `Scan` | source (+ the same order-only edges) | `.ddi` (P1689 JSON) | Yes | Exists when modules are enabled (§5.3) |
| `CollateDyndep` | all `.ddi` of a target + upstream module maps | `.dd` (dyndep), module map | No (cheap) | Restat. Only writes if changed. |
| `Pch` | header, response file | `.pch`, `.obj` (MSVC `/Yc` object) | Yes | |
| `Archive` | objects | `.lib` / `.a` | Yes | |
| `Link` | objects, libs, `.def`, manifests, resources | exe/dll, import lib, `.exp`, `.pdb`, `.ilk` | Configurable (default: yes for Release, no for Debug `/INCREMENTAL`) | Pool `link` |
| `Custom` | declared inputs, tool binary | declared outputs | Opt-in (`cacheable = true` in manifest) | §5.12 hermeticity |
| `Copy` | file | file | No (cheap) | Runtime DLL deployment |
| `Stamp` | anything | stamp file | No | Phony grouping |

### Node identity

An action's **identity** is a BLAKE3 hash over the canonical encoding of:

1. `kind`
2. the tool's `ToolFingerprint` (binary hash, version, target triple, captured-environment hash, SDK hash)
3. **the full final argv**, in order, after every expansion, with paths in portable form (Doc 7 §7.6) for cache purposes and in absolute form for local identity
4. the **response-file content** (not its path)
5. the environment block identity (the sanitized environment the process will see)
6. declared input *paths* and output *paths*
7. the working directory

Any change in any of these items is a different action. There is no "flags changed but same node" state, which is what Ninja approximates with its command hash in `.ninja_log`. **The action key used for up-to-date checks and caching** is `identity` + input *contents* (Doc 6 §6.2).

### Identity of the target/config space

The same source compiled in two configurations, or into two targets with different flags, is two distinct actions with two distinct object paths. Object paths are `out/<cfg>/<target>/<hash8(source-relpath)>_<stem>.obj`. The stem keeps them readable, and the hash keeps paths short and avoids collisions between `a/x.cpp` and `b/x.cpp`.

## 5.2 Static and dynamic dependencies

| Edge type | Known when | Source | Triggers rebuild | Orders execution |
|---|---|---|---|---|
| Explicit input | Plan time | Manifest (sources, link inputs) | Yes | Yes |
| Implicit input | Plan time | Toolchain rules (PCH, rsp, `.def`) | Yes | Yes |
| Order-only | Plan time | Generated-header rule (§5.4) | **No** | Yes |
| Discovered (header) | After the action runs | `/sourceDependencies` JSON, `/showIncludes`, `-MD` depfile | Yes, on the next build | No (already ran) |
| Dyndep | After a `CollateDyndep` action runs, *during the same build* | P1689 scan collation | Yes | **Yes, for actions not yet started** |

**Discovered dependencies** are stored per action in the build state as the full list of paths read (absolute), with their `FileSig` at read time (Doc 6). On the next build they act as implicit inputs. A first build does not need them, because the source has never been compiled. This is Ninja's `deps = msvc` / `deps = gcc` model, which is proven correct for headers that exist *before* compilation. Generated headers need §5.4 in addition.

**Comparison with Ninja.** Ninja stores discovered dependencies in `.ninja_deps` (binary, append-only) and checks them by mtime only. We store them with signatures, so a header that is *replaced by an older file* (backup restore, branch switch with tools that preserve mtime) is detected by a change in `fileId` or `mtime`. Ninja's "newer than output" test misses it (Doc 6 §6.4).

## 5.3 Dyndep and modules (designed now, shipped later)

> **As built:** modules shipped without scan steps and without dyndep. Windhover reads module declarations and imports in-process while it plans, so the graph has its real edges from the start; see "C++20 modules" in `docs/design/m6-notes.md`. The dyndep design below stays an option for generated sources that declare modules, which are not supported yet.

```
Scan(a.cpp) ─┐
Scan(b.cpp) ─┼─> CollateDyndep(target T) ──> T.dd ──(dyndep)──> Compile(a.cpp), Compile(b.cpp)
Scan(c.cpp) ─┘                ^
                              └── upstream targets' module maps (T depends on U: U.modmap)
```

Rules:
1. Every `Compile` in a module-enabled target has `dyndepSource = T.dd` and an order-only edge on `CollateDyndep(T)`.
2. When `CollateDyndep(T)` finishes, the scheduler loads the fragment and calls `DynEdges::apply`, adding `Compile(x) → BMI(m)` edges for every `import m` and `BMI(m)` as an output of the `Compile` exporting `m`. It then **re-runs cycle detection on the affected subgraph**. A module import cycle is a user error, reported with the module names.
3. An action whose `dyndepSource` has not been loaded is **never** `Ready`, even if all its static dependencies are satisfied. This is the same rule as Ninja's.
4. `CollateDyndep` is restat-like: it writes `T.dd` only if the bytes differ. A scan change that does not alter the import/export structure therefore causes no downstream reordering or rebuilds.
5. BMIs are config-specific and compiler-version-specific. Their cache keys include the full compile identity. They are never shared across configurations (Doc 7 §7.8).
6. Cross-target: the module map of `U` (the exported module name → BMI path) is an input to `CollateDyndep(T)` when `T` depends on `U`.

**Ninja equivalence:** this maps one-to-one onto Ninja's `dyndep` binding ([manual](https://ninja-build.org/manual.html)), the mechanism CMake uses for modules ([PR #1521](https://github.com/ninja-build/ninja/pull/1521)). v1 emits it unchanged.

## 5.4 Order-only dependencies and generated headers

**The problem.** `gen/config.h` is produced by a `Custom` action. `a.cpp` includes it. On a clean build, the header dependencies of `a.cpp` are not yet known, so without an edge `Compile(a.cpp)` could run before the header exists and fail (or worse, pick up a stale copy from another include path). After the first build, the discovered dependency records the edge. But making *every* compile in the target depend on *every* generated header causes spurious rebuilds whenever any generated header changes.

**The rule.**
1. Each target `T` gets a **`T.gen-headers` stamp action** (a phony) whose inputs are all generated headers *declared* by `T` and by every target `T` depends on through PUBLIC or INTERFACE edges.
2. Every `Compile` in `T` gets an **order-only** edge to `T.gen-headers`. This guarantees existence before compiling, and it never triggers rebuilds by itself.
3. Rebuild triggering happens only through discovered dependencies. If `a.cpp` actually includes `config.h`, the discovered-dependency record makes `config.h` an implicit input from the second build on.
4. Generators run under **write-if-changed** semantics. The engine compares the new output's content hash with the previous one and, if they are identical, restores the previous signature (restat, §5.11). An unchanged regenerated header therefore never triggers downstream compiles.
5. **Validation:** after a compile, every discovered header located under the build root must be a declared output of some action that the compile is ordered after (directly or transitively). Otherwise the build fails with `E2101 undeclared generated input` (§5.12). This turns a latent race into a deterministic error.

**Granularity trade-off (decided).** The order-only edge is target-wide, not per-file. This costs some parallelism on clean builds: all of `T`'s compiles wait for all of `T`'s visible generators. It is correct and simple. Generators are usually fast, so the cost is small [Estimated]. Per-file precision would need scanning before generating, which is circular.

## 5.5 Cycle detection and reporting

- **When:** at `GraphBuilder::freeze()` (static graph) and after each dyndep application (affected subgraph only).
- **How:** iterative Tarjan SCC over action nodes (artifacts are collapsed into producer→consumer edges), O(V+E). Every SCC of size > 1, and every self-loop, is reported. Detection never stops at the first cycle, so the user sees all of them.
- **Report:** the cycle is translated back into **user vocabulary**: targets, manifest locations, and the edge kind that created each hop.

```
error[E2001]: dependency cycle between targets
  --> windhover.toml:14:16
   |
14 | dependencies = ["render"]
   |                 ^^^^^^^^ `core` depends on `render` (public)
  --> render/windhover.toml:9:16
   |
 9 | dependencies = ["core"]
   |                 ^^^^^^ `render` depends on `core` (public)
   = note: cycle: core -> render -> core
   = help: move the shared code into a third target, or make one edge `private` and
           break the include dependency
```

For module cycles: `error[E2003]: module import cycle: engine.math -> engine.simd -> engine.math (src/math.ixx:3, src/simd.ixx:5)`.

## 5.6 Scheduling: states and ready queue

```mermaid
stateDiagram-v2
  [*] --> Blocked
  Blocked --> Ready: all static deps done\nand dyndep loaded
  Blocked --> UpstreamFailed: a dep failed
  Ready --> Skipped: up to date
  Ready --> Waiting: dirty; needs resources
  Waiting --> Running: resources granted
  Waiting --> Cancelled: cancel requested
  Running --> CacheRestore: cache hit (lookup happens\nbefore spawn)
  CacheRestore --> Succeeded: outputs restored
  CacheRestore --> Running: restore failed (fallback)
  Running --> Succeeded: exit 0 + outputs present
  Running --> Failed: nonzero exit / missing output\n/ undeclared-input violation
  Running --> Cancelled: cancel / fail-fast
  Succeeded --> [*]
  Skipped --> [*]
  Failed --> [*]
  Cancelled --> [*]
  UpstreamFailed --> [*]
```

`CacheRestore` belongs to the `Running` resource class but needs only an I/O slot, not a CPU slot (§5.7).

**Algorithm.**
- `pendingDeps[a]` counts unfinished static predecessors, plus 1 if `a` has an unloaded `dyndepSource`.
- When an action finishes `Succeeded` or `Skipped`, decrement each consumer's count. At zero, the consumer moves to `Ready`.
- The ready set is a **max-heap by priority** (§5.7). Ties break on a deterministic secondary key (action identity) so that scheduling is reproducible in tests.
- The up-to-date check runs on the scheduler's I/O threads at `Ready` time, *not* at plan time. Only actions that might run are checked, and the check sees outputs of upstream actions that just finished. This is the mechanism that gives early cutoff (§5.11).
- `Skipped` actions propagate exactly like `Succeeded`.

**Threads:** one scheduler thread owns all state (no locks on the graph). A small I/O pool (default 4 threads) does stats, hashing and cache I/O. Process completion is detected with `WaitForMultipleObjects` in chunks of 64, or an IOCP job-notification port (`JOBOBJECT_ASSOCIATE_COMPLETION_PORT`). With IOCP, a single thread waits on every running job's completion.

## 5.7 Priorities and resources

### Critical-path prioritization

- `priority(a) = est(a) + max over consumers c of priority(c)`: the longest path from `a` to any sink, in estimated microseconds. It is computed once per build in reverse topological order, O(V+E). After dyndep loads, priorities are recomputed for the affected subgraph.
- **`est(a)` comes from history:** each `ActionRecord` stores its duration. The estimate key is `(target, source-relpath, kind)`, deliberately *excluding* flags, so a flag change keeps its history. It uses an EWMA with α = 0.3.
- **Fallback when there is no history:** compile = median compile time of the same target, else of the project, else 1 s. Link = 0.05 s per MiB of total input size [Estimated heuristic, recalibrated by the first build]. Custom = 0.5 s.
- Ninja note: recent Ninja releases are reported to schedule by critical path using `.ninja_log` history. Verify the version (Doc 0); if so, v1 inherits this for free.

### Resource model

| Resource | Capacity | Default requests |
|---|---|---|
| CPU slots | `-j` (default: logical cores) | compile 1, link 1 (lld-link with `/threads`: configurable), custom 1 |
| Memory budget (MiB) | 80% of `ullAvailPhys` at start, re-sampled every 2 s | from history `peakMemMiB` (Job Object accounting); fallback compile 600, link 2000, LTCG link 6000 |
| Named pools | user-defined + built-in `link` (depth = max(1, cores/4)) and `console` (depth 1) | as declared |
| I/O slots | 2 × cores for cache restores and copies | restore 1 |

**Admission rule:** a waiting action starts only if its CPU slots fit, its pool has room, **and** `sum(memEstimates of running) + its estimate ≤ budget`. The sole exception is the case where nothing is running at all (this guarantees progress). If live free memory drops below 10% of total, new admissions pause until it recovers. This is a guard against estimates being wrong.

Comparison: Ninja has static pools only ([manual](https://ninja-build.org/manual.html)). Our `link` pool reproduces the common CMake idiom (`JOB_POOL_LINK`). The memory model is an addition that matters for LTCG and `/DEBUG:FULL` links on 16–32 GB machines [Hypothesis: prevents paging-induced slowdowns in clean Release builds with many LTCG executables; benchmark scenario 6].

### I/O bottlenecks

- Cache restores are I/O-bound. They use the I/O slot class, so that 16 restores and 16 compiles can run at once.
- Hashing large outputs (PDBs, static libraries) uses BLAKE3's multithreaded mode on the I/O pool, and only when needed: when the output is cacheable, or for restat.
- Avoid temporary-file churn: response files are written once per content hash (`out/rsp/<hash>.rsp`) and reused across builds.

### Windows process-launch overhead

- Spawn on a dedicated thread, with `CreateProcessW` + `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` (inherit only the pipes). Use the `CREATE_SUSPENDED` → assign to Job Object → `ResumeThread` sequence, so that no child can escape the job.
- Read stdout and stderr through one overlapped pipe per process, on the IOCP thread.
- Never use `cmd.exe` (§5.9; Doc 2, assumption 7).
- [Hypothesis] Under the native executor, launch overhead per action is lower than under Ninja + cache wrapper, by roughly one process creation per action (the wrapper). Measure it in scenario B.

## 5.8 Failures: fail-fast and keep-going

| Mode | Behavior |
|---|---|
| `--fail-fast` (default for interactive terminals) | On the first `Failed`, stop admitting new actions. Let running actions **finish** (their results are useful and cached) unless `--fail-fast=kill`, in which case cancel them (§5.9). Exit non-zero. |
| `--keep-going[=N]` (default for CI, `N = ∞`) | Continue scheduling every action whose inputs do not depend on a failed action. Actions downstream of a failure become `UpstreamFailed` and are reported in one summary line per target. Stop after N failures. |

- A failed action **writes nothing to the cache** and **no success record to the build log**. Its outputs are deleted, or left in temporary files that are cleaned up. An object file from a failed compile must never be considered up to date.
- Compiler output is buffered per action and printed atomically on completion, in completion order. Failures are re-printed in a final summary.
- "Missing declared output after exit 0" is a failure (`E2102`). The action's command is shown together with the missing path.

## 5.9 Cancellation and process trees (Windows)

- **Every spawned process is assigned to one build-wide Job Object** before it runs (created suspended, then assigned, then resumed). The job has `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so if Windhover itself crashes or is killed, the OS kills every child, grandchild (`mspdbsrv.exe` if any, `vctip.exe`, compiler sub-processes) and custom-command tree.
- Nested jobs (Windows 8+) let each action also get its **own child job**, used for per-action kill, peak-memory accounting (`JobObjectExtendedLimitInformation`) and CPU-time accounting.
- **Ctrl+C:** first press → graceful. Stop admissions, send `CTRL_BREAK_EVENT` to process groups that were created with `CREATE_NEW_PROCESS_GROUP`, and wait up to 2 s. Second press, or timeout → `TerminateJobObject` on every action job. Partial outputs are deleted (§5.11). The build log stays consistent because no record was appended for the killed actions.
- **`mspdbsrv.exe`:** only used with shared-PDB `/Zi`, which is off by default. If it is used, it is spawned by `cl` and may outlive the action. It is inside the build-wide job, so it dies with the build. This is intended: a lingering `mspdbsrv` holding PDB locks is a known source of "file in use" failures.
- POSIX: `setpgid` + `kill(-pgid)`. Linux ≥ 5.3: optionally use a `pidfd` per action.

## 5.10 Nested parallelism and oversubscription

**Sources of nested parallelism:** vcpkg (each port build runs CMake + Ninja with up to `VCPKG_MAX_CONCURRENCY` jobs, default logical cores + 1 ([docs](https://learn.microsoft.com/vcpkg/users/config-environment))). Custom commands that invoke sub-builds. `cl /MP`. lld-link `/threads`.

**Policy (decided):**
1. **The vcpkg install is a separate phase that does not overlap with compilation.** Windhover runs `vcpkg install` with `VCPKG_MAX_CONCURRENCY = jobs` and nothing else concurrently. This is simple and guarantees no oversubscription. Cost: no overlap between dependency builds and project compiles. That cost only appears when dependencies change, and with binary caching it is restores, not builds. Overlapping (compiling targets that do not depend on pending ports) is a post-1.0 optimization.
2. **Windhover acts as a jobserver server** for custom commands and sub-builds. It creates `jobs − 1` tokens. On Windows the GNU make protocol uses a named semaphore (`--jobserver-auth=<name>` in `MAKEFLAGS`); on POSIX a FIFO (make ≥ 4.4) or a pipe. The jobserver environment is passed to `Custom` actions that declare `jobserver = true`. Such an action holds 1 CPU slot plus whatever tokens it acquires. Ninja has gained jobserver *client* support in recent versions [needs verification], which means a nested Ninja would then cooperate.
3. **Windhover as a jobserver client:** if `MAKEFLAGS` carries jobserver auth when Windhover starts (Windhover invoked from make, or from another Windhover), Windhover acquires a token before each action beyond its implicit first slot.
4. `/MP` is never emitted by Windhover. Parallelism is across actions only, which keeps per-TU caching and accounting.
5. Total threads per link (lld-link `/threads:N`) count against CPU slots as `N` when declared in the toolchain policy.

## 5.11 Restat pruning, atomic outputs, persistence and recovery

### Restat (early cutoff)

After an action succeeds:
1. Stat its outputs. For each output with a previous record, if `size` matches, compute the content hash (only for outputs that feed further actions; skip final executables). If the hash equals the recorded hash, mark the output **unchanged**.
2. A consumer's up-to-date check (performed at its `Ready` time, §5.6) compares *input content hashes* to its record (Doc 6). An unchanged output therefore makes its consumers `Skipped` automatically. No special restat flag is needed in the native engine: early cutoff falls out of content-based keys.
3. Typical wins: regenerated headers with identical content; `.lib` files whose objects did not change; import libraries (`.lib` from a DLL link) that do not change when only the DLL's implementation changed. **This last case is the important one:** it stops "edit a .cpp in a DLL" from relinking every DLL consumer [Hypothesis: large saving for multi-DLL projects; benchmark scenario D-variant]. link.exe rewrites the import library even if its content is unchanged. Content comparison catches that; Ninja needs `restat = 1` plus a wrapper that preserves the mtime when the content is unchanged.

### Atomic outputs

- Tools write directly to their final paths (we cannot redirect `cl`). Atomicity therefore comes from the **record, not the file:** an output is valid only if a log record for the producing action exists *and* its signature matches the file on disk.
- Before running an action, Windhover **deletes** its declared outputs, or moves them to `out/.trash` when restat needs the old hash; the hash is kept in the record anyway. A crash mid-action therefore leaves either no file or a file whose signature matches no record. Both are dirty.
- Files Windhover writes itself (cache restores, generated `build.ninja`, `graph.bin`, `compile_commands.json`, copies) use temp-in-same-directory + `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`.

### Build log format (crash-consistent)

- **Append-only file** `.windhover/state/log`. Each record is framed as `[u32 length][u32 crc32c][payload]`, and the payload is a versioned binary `ActionRecord`.
- **Write order per action:** (1) the process exits; (2) stat and hash the outputs; (3) append the record (buffered); (4) flush the buffer every 100 records or every 500 ms. No `fsync` per record. `FlushFileBuffers` runs once at build end and before compaction.
- **Recovery on open:** replay records until the first frame with a bad length or CRC. **Truncate there.** A lost tail only means some actions rebuild, never that a stale output is accepted, because a record is the *only* thing that makes an output valid.
- **Clean-shutdown marker:** `.windhover/state/clean` is written at the end of the build and deleted at the start. If it is absent at open, the previous build crashed. Every record written in the last session is then **verified**: output signatures are re-statted, and outputs up to 64 MiB are content-hashed. This covers the "NTFS metadata committed, data not yet flushed" power-loss case [Estimated cost: < 1 s for the reference project].
- **Compaction:** when the log exceeds 2× the live record size, write a fresh log containing only the latest record per action, via temp + rename.
- **Format versioning:** a header contains the magic, the format version, the Windhover version and the hash algorithm id. A mismatch means a full rebuild of state (outputs are re-validated by hashing, not rebuilt blindly).

### Interrupted builds

On the next run, no special path is needed. Actions without valid records are dirty. Outputs that lack records are overwritten. Temporary files in `out/.tmp` older than the current session are deleted at start-up.

## 5.12 Undeclared inputs and hermeticity

**Target hermeticity level: "declared + observed", not sandboxed.** Windows has no cheap sandbox. Bazel's Windows execution is non-sandboxed for the same reason. Instead:

| Input class | How it is guaranteed |
|---|---|
| Sources, link inputs | Declared in the manifest |
| Headers | Observed (`/sourceDependencies`, depfiles) and **classified**. Each observed path must fall under an *allowed root*: the source tree, a declared generated output, the toolchain root, the SDK root, the vcpkg installed tree (by triplet) or a declared `external_roots` entry. Anything else is `W2103 undeclared external input` (warning by default, error in `--strict`), because it makes the build non-portable and uncacheable. |
| Generated headers read from the build tree | Must be a declared output ordered before the reader, else `E2101` (§5.4) |
| Compiler and linker binaries | Part of `ToolFingerprint` |
| Environment | Sanitized: the child sees *only* the captured toolchain environment plus an allowlist (`SystemRoot`, `TEMP`/`TMP` pointing into `out/.tmp`, `PATH` reduced to the toolchain directories). `CL`, `_CL_`, `LINK`, `_LINK_`, `INCLUDE`, `LIB`, `LIBPATH` from the *user's* shell are **removed** unless the manifest opts them in, in which case they enter the key (Doc 6 §6.3). |
| Custom-command inputs | Declared only. A tool that reads undeclared files is a correctness hole we **cannot** detect without tracing. Mitigation: `cacheable = false` by default for custom commands, plus documentation. Post-1.0 option: file-access tracing via Detours-style interception, as MSBuild's FileTracker and BuildXL do. |
| Run and test steps | `PATH` reduced to the output directory, the triplet `bin` for the config and `%SystemRoot%\System32`; runtime DLLs deployed by import scan (Doc 9 §9.6.1). S2 showed that an inherited `PATH` can make a test pass against the wrong DLL. |
| Time, randomness | `__DATE__` and `__TIME__` are flagged by `/experimental:deterministic` where available (Doc 8 §8.5); `SOURCE_DATE_EPOCH` is set for custom commands |

## 5.13 Mapping to the Ninja executor (v1)

| Mechanism | Native engine | Emitted for Ninja | Guarantee lost or kept under Ninja |
|---|---|---|---|
| Action identity | BLAKE3 over argv + rsp + env + tool fp | Command line includes the rsp **content hash in its path** (`@out/rsp/<hash>.rsp`) and the **env block file named by its hash** (`ninja -t msvc -e out/env/<hash>.env -- cl ...`), so Ninja's command hash covers both | Kept |
| Tool binary change | Tool fp in identity | The env block file is named by `hash(env contents ‖ tool fp)`. A compiler update therefore changes the env file path, which changes the command line, which changes Ninja's command hash and rebuilds every affected edge. A no-op `/D` define was rejected because it pollutes the preprocessor. | Kept |
| Header deps | `/sourceDependencies` + signatures | `deps = msvc` (`/showIncludes`) or a depfile converted from `/sourceDependencies` by a tiny wrapper | Weaker: mtime-newer-than only |
| Order-only / generated headers | §5.4 | `||` order-only inputs to a phony per target | Kept |
| Dyndep | §5.3 | `dyndep =` binding | Kept |
| Restat / early cutoff | Content-hash based | `restat = 1` on generators + write-if-changed wrapper; `restat = 1` on links with an import-lib preserve-mtime-if-same wrapper | Kept for declared cases |
| Pools | CPU + memory + named | Named pools only (`link` pool) | Memory-awareness lost |
| Critical path | History-based | Ninja's own (version-dependent) | Approximately kept |
| Cache | In-process | `wind cache-exec` launcher wrapper per action | Kept, at about +1 process per action |
| Cancellation | Job Objects | Ninja on Windows uses its own process handling. Windhover runs `ninja.exe` inside a Job Object with `KILL_ON_JOB_CLOSE` | Kept (coarse) |
| Crash consistency | Our log | `.ninja_log`, `.ninja_deps` | Ninja's model (well tested) |
| Undeclared input check | In-process after each compile | The `wind cache-exec` wrapper performs the classification on the dependency JSON | Kept, wrapper cost |

**Gate G1 (Doc 12) considers replacing Ninja only if** the lost guarantees above (mtime-only header checks, no memory-aware scheduling) or the wrapper cost (scenario B) show up as measured problems on real projects.
