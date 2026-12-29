# 2. Competitive Landscape and Challenged Assumptions

## 2.1 Competitive landscape

None of these tools is "slow" at what it was designed for. The question for each is what Windhover must match to be credible, and where a gap is left.

| Tool | Architecture (short) | Does well | Windhover must match | Real gap Windhover could exploit |
|---|---|---|---|---|
| **CMake** | A meta-build system. A Turing-complete language is evaluated at configure time. Generators emit Ninja, Makefiles, VS `.sln`/`.vcxproj`, or Xcode projects. `try_compile` probes the toolchain by building tiny projects. | Ubiquity. Every library exports CMake packages. IDE support everywhere (VS, CLion, VS Code). Covers every platform and toolchain. File API for tools. Presets. | Package consumption (via the probe, Doc 9). `compile_commands.json`. IDE "Open Folder" workflows. Multi-config. | Configure-time cost and opacity on Windows (`try_compile` per probe, vcpkg install inside configure). A language most users write badly. Debug/Release pitfalls on MSVC left to the user. `/Zi` default hostile to caching (CMP0141 required to change it). |
| **Ninja** | A low-level executor. Loads a pre-generated graph, stats inputs, compares mtimes plus a command hash from `.ninja_log`, and runs commands. Depfiles are stored in `.ninja_deps`. Features: pools, `restat`, `dyndep` (≥ 1.10). ([manual](https://ninja-build.org/manual.html)) | Very fast no-op. Simplicity. Correct-enough mtime model. `deps = msvc` parses `/showIncludes` natively. `-t msvc -e` environment blocks on Windows. | Its no-op speed and incremental correctness, exactly. | Little at this project size. Minor gaps: mtime-newer-than semantics (Doc 6 §6.4), no content hashing, no cache, no memory-aware scheduling. **We reuse Ninja rather than compete with it** (D1). |
| **Make** | Recursive or non-recursive makefiles. mtime-based. GNU jobserver for nested parallelism. | Ubiquity on Unix. The jobserver protocol. | Nothing beyond what Ninja gives. | Not a competitor on Windows. The jobserver protocol is worth *speaking* (Doc 5 §5.10). |
| **MSBuild** | XML project evaluation, then target and task execution. Node reuse (worker processes kept alive). `/m` parallelism across projects, `/MP` inside a project. Deep VS integration. | The Windows default. Visual Studio debugger, IntelliSense and Test Explorer integration. vcpkg MSBuild integration. Incremental linking and PDB handling tuned by Microsoft. | **VS debugging experience.** Users must be able to F5 in Visual Studio. "Open Folder" with `CMakeSettings`-style or `launch.vs.json` config, or a generated `.sln` (post-1.0). | Project-level parallelism granularity. `/MP` inside a project plus `/m` across projects oversubscribes or starves. Slow no-op across many projects [Hypothesis]. Verbose XML. No content-addressed cache. |
| **Bazel** | Hermetic, sandboxed actions. Starlark rules. Long-running server (Skyframe). Remote cache and execution through REAPI. | Correctness through hermeticity. Remote caching and execution at scale. Content-addressed everything. | Cache key discipline. REAPI compatibility. | Windows/MSVC friction: symlinks, path lengths, sandboxing is unavailable on Windows. Heavy for small teams. vcpkg integration is awkward. |
| **Buck2** | Rust. DICE incremental computation engine with early cutoff ([docs](https://buck2.build/docs/insights_and_knowledge/modern_dice/)). Daemon. Starlark rules. REAPI-native. | Fast incremental analysis. Remote execution. Dynamic dependencies are first-class. | Dynamic-dependency design ideas. | The same Windows and small-team friction as Bazel. Prelude C++ rules are not MSVC/vcpkg-first. |
| **Meson** | Python front end with a non-Turing-complete DSL. Generates Ninja (or VS). Wraps; pkg-config-first dependency model; can call CMake for dependencies through `cmake` subprojects and dependency lookup. | Clean language. Fast configure. Good defaults. Very credible. | Its language ergonomics and configure speed. | Python dependency. MSVC is a second-class experience for some projects. vcpkg is not first-class. Its CMake-dependency path is "run CMake", the **same approach this plan picks** (validation of decision D3). |
| **build2** | Complete toolchain plus package manager (cppget). Its own manifest and buildfile language. In-process compilation database. Strong C++ modules work. | Modules. Hermetic-ish package management. A careful correctness model. | Module dyndep handling ideas. | Steep learning curve. Its own ecosystem instead of vcpkg. Small user base. |
| **xmake** | Lua-based. Integrated package manager (xrepo) that can also pull vcpkg and Conan packages. Can build directly or generate Ninja, VS or CMake. | Fast to start. Integrated packaging. Good Windows support. Popular in China and with game developers. | Its "one-file to a working build" experience, including vcpkg pulls. | The Lua script is Turing-complete, so it inherits the same evaluation risks as CMake. Less emphasis on cache correctness and determinism. |
| **FASTBuild** | Its own BFF config language. Built-in caching (preprocess plus hash) and distribution. Unity builds. Generates VS projects. Popular in Windows game development. | A distributed, cached MSVC pipeline. Unity. VS solution generation. | Cache hit behavior on MSVC; unity-build ergonomics. | A verbose config language. No package manager integration. Small community. Cache-key semantics need verification (Doc 0, item 9). |
| **ccache** | A compiler wrapper. Direct mode (manifest of headers) or preprocessor mode. Supports MSVC since 4.6 with limitations (`/Zi` unsupported). | Mature. Local plus remote storage (HTTP, Redis). | Direct-mode hit rates; robustness. | Compiles only. No link or custom-step caching. |
| **sccache** | A compiler wrapper with a client/server process. Storage on S3, GCS, Azure, Redis, GHA. MSVC needs `/Z7`, or `/Zi` with a unique `/Fd` per object ([README](https://docs.rs/crate/sccache/0.14.0/source/README.md)). Distributed compilation. | Remote backends. MSVC support. Rust compilation. | Remote backends, at least through REAPI. | Compiles only. One process launch per compile is added. |
| **IncrediBuild** | Commercial distribution and caching by process virtualization. Deep VS integration. | Distribution of any process tree. VS integration. | Not a target. Distribution is out of scope for v1. | Cost. Closed source. |

### 2.1.1 Gaps Windhover can realistically exploit

1. **Configure-step cost and opacity with vcpkg on Windows.** Content-keyed caching of toolchain probes and package resolution, and no CMake-language evaluation for the user's project (Doc 1 §1.2 H and I).
2. **MSVC correctness defaults.** `/Z7` for cacheability, consistent `/MD` vs `/MDd` and `_ITERATOR_DEBUG_LEVEL` across the whole graph *including dependencies*, deterministic flags, and safe Release-dependency-in-Debug opt-in (Doc 7 §7.8, Doc 9 §9.6).
3. **A declarative manifest** with usage requirements and conditionals but no Turing-complete language (Doc 10).
4. **An inspectable, correct action cache** covering compiles, links and custom steps, with `wind explain <output>` answering "why did this rebuild / why was this a miss" (Docs 6 and 7).
5. **Diagnostics and profiling built in:** a critical-path report, per-TU header cost, and a Chrome-trace export (Doc 4, profiler).

## 2.2 Challenged assumptions

### Assumption 1: "Replacing CMake removes CMake from the workflow." — **REJECTED**

- **vcpkg ports are CMake scripts.** `portfile.cmake` runs under CMake, and vcpkg downloads its own pinned CMake. Even with Windhover in place, CMake runs every time a port builds.
- **Package metadata is CMake code.** Exported `*Targets.cmake` files use `add_library(... IMPORTED)`, `set_target_properties`, per-config `IMPORTED_LOCATION_<CONFIG>`, `INTERFACE_LINK_LIBRARIES` with generator expressions (`$<$<CONFIG:Debug>:...>`, `$<LINK_ONLY:...>`), and `find_dependency` chains. Many `*Config.cmake` files run arbitrary logic: they search for system libraries, check versions, and branch on platform.

**Options evaluated:**

| Option | Coverage | Correctness | Cost | Verdict |
|---|---|---|---|---|
| Parse `*Targets.cmake` natively (subset interpreter) | High for files CMake auto-generates; low for hand-written `*Config.cmake` | Fragile. Generator expressions and `find_dependency` recursion. | XL, plus endless edge cases | Reject as the primary path. Possibly a fast path later, verified against the probe. |
| pkg-config `.pc` files | Partial on Windows | Often missing per-config variants (`d` suffixes) | S | Use as a secondary source |
| vcpkg `usage` file | Every port has one (or a heuristic) | Plain text meant for humans ([docs](https://learn.microsoft.com/vcpkg/maintainers/handling-usage-files)) | — | Use only to *discover target names* to probe |
| CPS (`.cps` JSON) | Near zero today; growing after CMake 4.3 ([release notes](https://cmake.org/cmake/help/v4.3/release/4.3.html)) | Designed for this exact purpose. No generator expressions ([Kitware](https://www.kitware.com/common-package-specification-is-out-the-gate/)). | M | **Use first wherever present.** Strategic. |
| **CMake probe**: generate a tiny project, `find_package` the packages, dump resolved properties per config with `file(GENERATE)` | Everything CMake can consume | As correct as CMake itself | M; runs only when deps change | **Primary path (decision D3)** |
| Hybrid | — | — | — | **Chosen: CPS, then probe, with pkg-config as a validation and diagnostic aid.** |

Conclusion: CMake leaves the *user's project*. It stays in *dependency land*, invoked by vcpkg and by our cached probe. Doc 9 gives the design. This is the top technical risk (R1 in Doc 14).

### Assumption 2: "Ninja is a bottleneck." — **REJECTED for the target project size**

Doc 1 §1.2 puts Ninja-attributable overhead below 5% of wall-clock time in every scenario except the no-op, and the no-op costs tens of milliseconds [Estimated]. Ninja was designed for Chromium's roughly 30k-step graph ([Martin 2020](https://neugierig.org/software/blog/2020/05/ninja.html)), about 30× larger than the reference project. The historical comparison of a no-op Chromium build, "under a second" vs make's "10 seconds", comes from secondary reporting ([LWN](https://lwn.net/SubscriberLink/706404/16c7573f7b6bd7e3/)) [Measured/Cited, secondary]. Spike S1 measures Ninja directly on Windows. The decision is to reuse Ninja (D1).

What *could* make Ninja the wrong executor later, which is gate G1 in Doc 12:
- Content-hash-based rebuild decisions are wanted (Ninja is mtime-only).
- Memory-aware dynamic scheduling is needed (Ninja pools are static).
- Cache lookups need to be in-process to avoid one wrapper process per action (a measurable cost: Doc 1 scenario B).
- Process-tree cancellation semantics on Windows turn out to be inadequate.

### Assumption 3: "A persistent daemon gives meaningful speedups." — **REJECTED for v1**

| Factor | Daemon (Bazel, Buck2) | No daemon (Ninja) |
|---|---|---|
| What it saves | Re-parsing the build description, re-loading the graph, and re-statting files (with a file watcher). In Bazel and Buck2, also re-running *analysis* of Starlark rules, which is expensive. | Nothing to save if loading is cheap |
| Reference-project saving | Graph load plus stat ≈ 30–100 ms [Estimated] → saves ≤ 100 ms per build | — |
| Memory | Hundreds of MB to GB for Bazel-scale servers | 0 between builds |
| Staleness risk | The watcher must be perfect. Windows `ReadDirectoryChangesW` drops events on buffer overflow, has trouble with network shares and subst/junctions, and does not see changes made while the daemon was down. The NTFS USN journal is more robust but needs volume handles (fine for the user's own files on NTFS; not ReFS-specific). | None, because the tool stats every time |
| Failure mode | Silent stale builds; "kill the server" as a folk remedy | Slower, never wrong |

Our tool has no rule-analysis phase that is expensive. The manifest is declarative, and loading a cached graph is cheap. So the daemon's main benefit (amortized analysis) does not exist here.

**What a no-daemon design must do to stay competitive:**
1. Keep the derived graph in a binary, memory-mappable cache file (`.windhover/graph.bin`), validated by a single hash of the manifest set plus the toolchain fingerprint. Never re-derive the graph on no-op.
2. Stat with batched directory enumeration (`FindFirstFileExW` with `FIND_FIRST_EX_LARGE_FETCH`, or `GetFileInformationByHandleEx(FileIdBothDirectoryInfo)`), parallelized per directory. One directory read replaces N `stat` calls [Hypothesis: 3–10× fewer syscalls for header-dense directories; measured in S1].
3. **Optionally** use the USN journal as a *hint*. Read the journal from the last recorded USN. If it is contiguous and the volume ID matches, restrict stats to the changed file IDs. On any discontinuity, fall back to a full stat. The hint can only add work; it can never skip a file that a full stat would have found changed. Post-1.0.
4. Glob evaluation with directory-mtime shortcuts (Doc 2, assumption 5).

### Assumption 4: "Debug and Release artifacts can be shared." — **MOSTLY REJECTED**

On MSVC, the Debug/Release split changes ABI in several independent ways:

- **`/MDd` vs `/MD`** (and `/MTd` vs `/MT`) selects a different CRT and C++ standard library DLL (`msvcp140d.dll` / `ucrtbased.dll` vs the release builds). Objects record the choice in a `/FAILIFMISMATCH:"RuntimeLibrary=..."` directive, and mixing them raises LNK2038.
- **`_ITERATOR_DEBUG_LEVEL`** (0, 1 or 2) changes the *layout* of standard containers and iterators. It defaults to 2 with `_DEBUG` and 0 otherwise. Objects also record it through `/FAILIFMISMATCH`, so mixing raises LNK2038.
- **`_DEBUG`** turns on debug-heap macros, `assert`, and library-specific debug code paths. These can change struct layout in third-party headers (for example, debug-only members).
- **`/GL`** (whole-program optimization) emits objects containing intermediate code (CIL-like). They can only be consumed by `link /LTCG` from the **same toolset version**, so they are not usable in non-LTCG links.
- **PDB settings** (`/Zi` + `/Fd`) bind objects to a PDB file path, and `/ZI` (Edit and Continue) changes code generation.

**Shareability matrix (short form; the full matrix is in Doc 7 §7.8):**

| Category | Shareable? | Conditions |
|---|---|---|
| Dependency-scan results (P1689 / `/sourceDependencies`) | Only if the preprocessor inputs are identical | Scan output depends on macros (`_DEBUG`, `NDEBUG`) and include paths, so it is keyed by the preprocessor-relevant flags. Shared only when those match. |
| Generated sources (code generators, embed tools) | **Yes** | When the generator's command and inputs do not depend on the configuration |
| Tool outputs (protoc, flatc, shader compilers run with the same flags) | **Yes** | As above |
| Compiled objects between Debug and Release | **Never** | Different flags in the key, so they are different actions anyway |
| Release-built *dependency libraries* consumed by a Debug *project* | **Explicit opt-in only** | All of: the project's Debug config uses `/MD` (not `/MDd`), `_ITERATOR_DEBUG_LEVEL=0`, no `_DEBUG` (or `_DEBUG` only through a project-local define that does not change third-party headers), and **no C++ standard-library types cross the dependency's ABI boundary in a way that depends on its debug mode**. The tool enforces the first three and warns about the fourth. Doc 9 §9.6. |
| `/GL` objects or LTCG libraries into non-LTCG links | **Never** | |

### Assumption 5: "Source globbing is free and correct." — **REJECTED (it has a cost and a correctness model)**

**Cost.** Detecting added and removed files means enumerating every globbed directory on every build. For `src/**/*.cpp` over 40 directories, that is 40 directory reads at about 20–100 µs each warm, so ≤ 4 ms [Estimated]. The fast path compares directory mtimes: on NTFS, a directory's last-write time changes when entries are added, removed or renamed. Re-enumerate only directories whose mtime changed, but **verify on every build** that the set of directories is the same (new subdirectories appear as entry changes in their parent). Network filesystems may not update directory mtimes reliably, so such paths fall back to full enumeration (detected by `GetVolumeInformationW` and the drive type).

**Correctness.**
- An added file must (a) re-derive the target's source list, (b) change the graph hash, and (c) not force a rebuild of unaffected TUs. The design does this because node identity is per-TU (Doc 5).
- A *removed* source must remove its object from the link line and **delete the stale object** from the output directory. Otherwise a later glob change could resurrect it.
- Editor temporary files (`#foo.cpp#`, `foo.cpp~`, `.foo.cpp.swp`) must be excluded by default patterns.
- Globs must be deterministic: sorted, with case-folding rules documented. NTFS is case-insensitive but case-preserving, so a rename that only changes case must not count as add plus remove.
- Globs over generated directories are forbidden: generated files must be declared outputs (Doc 10 validation `E0310`).

**Decision:** allow globs. Evaluate them on every build with the directory-mtime fast path. Record the expanded list in the build state. `wind explain` shows which glob produced which file.

### Assumption 6: "C++ modules can wait." — **ACCEPTED for shipping, REJECTED for design**

Modules make the graph dynamic. Which BMI a TU needs is known only after scanning it (P1689; MSVC `/scanDependencies` since VS 2022 17.2 ([docs](https://learn.microsoft.com/cpp/build/reference/scandependencies)); `clang-scan-deps`; GCC `-fdeps-format=p1689r5`). Compile order is then constrained by `import` edges *between TUs in the same target and across targets*.

What the v1 graph must already have (Doc 5 §5.3):
1. A **scan node type** per TU (unused in v1 unless modules are on), producing a P1689 JSON file.
2. A **dyndep collation node** per target that consumes all scan outputs plus upstream targets' module maps and emits a dyndep fragment. With the Ninja executor this is literally a Ninja `dyndep` file ([PR #1521](https://github.com/ninja-build/ninja/pull/1521)).
3. Edges whose set is **finalized late**. The scheduler must accept new edges for not-yet-started nodes after a dyndep node completes, and re-check for cycles.
4. **BMI outputs** as first-class artifacts with their own cache keys. A BMI is compiler-version-specific and flag-specific, so it is never shared across configurations.
5. Header units (`import <vector>;`) are out of scope until after 1.0.

### Assumption 7: "Windows overhead is negligible." — **REJECTED; it is the platform's main tax**

| Item | Assessment | Mitigation |
|---|---|---|
| Process creation | `CreateProcess` plus DLL loading is far costlier than `fork`/`exec`. `cl.exe` loads several large DLLs. With 300 compiles the cost is amortized by parallelism (≈ 1 s in scenario A), but it dominates all-cache-hit and wrapper-heavy builds (scenario B) [Estimated]. | Avoid wrapper processes where possible (in-process cache under a native executor, post-1.0 gate G1). Batch compiles: MSVC accepts multiple sources per invocation, and `/MP` inside a batch is an option for unity-less builds, but it breaks per-TU caching. Prefer PCH and unity. |
| Defender and antivirus | Real-time scanning on file create and close. Each object, PDB and temporary file is scanned. Dev Drive performance mode defers scans ([Microsoft Learn](https://learn.microsoft.com/defender-endpoint/microsoft-defender-endpoint-antivirus-performance-mode)). Vendor claim: up to 30% on builds [Measured/Cited, vendor]. | `wind doctor` reports Defender state and Dev Drive status. It does not add exclusions: that needs admin and is the user's security decision. Minimize temporary-file churn (no response-file spam; reuse response files keyed by hash). |
| NTFS metadata | Per-file `stat` is costlier than ext4. Directory enumeration returns attributes in bulk. Last-access-time updates are disabled by default on modern Windows. | Bulk enumeration (assumption 3). Avoid stat storms; cache the results of one build's stats for its whole duration. |
| Command-line length | `CreateProcess` limit is 32,767 UTF-16 chars; `cmd.exe` is 8,191. Link lines exceed this easily. | Never go through `cmd.exe`. Use response files (`@file.rsp`) for link and lib always, and for compile when > 8 KiB. **The response-file content is part of the action key** (Doc 6). |
| Path length | `MAX_PATH` (260) still applies to many tools unless they are long-path-aware *and* the system policy is enabled (needs admin). `cl.exe` and `link.exe` may fail on long object paths. | Keep build-tree paths short: `out/<cfg-hash8>/<target>/<obj-id>.obj` with hashed object names, not mirrored source paths. `wind doctor` warns when the path depth risks 260. Use `\\?\` prefixes in our own file APIs. |

### Assumption 8: "The name and file extension are fine." — **EXTENSION REJECTED; RENAMED TO WINDHOVER IN DECEMBER 2026**

- **"CMake" is a Kitware trademark.** "CMake+" implies affiliation or an official extension, and invites a cease-and-desist or forced rename after users adopt it. Renaming after adoption is expensive (docs, file names, CI scripts).
- **`.cpm` and "CPM" collide with CPM.cmake**, a widely used CMake package manager (`CPM.cmake`, `CPMAddPackage`). Search results, issue trackers and user mental models would mix up the two projects.
- **Recommendation:** use no custom extension. Use a **fixed manifest file name** in the style of `Cargo.toml` and `meson.build`, for example `<name>.toml`. Tools recognize TOML by extension, and the fixed name makes discovery trivial.
- **Owner decision: the name stays CMake+.** (Until December 2026: the product is now Windhover, which settles this risk.) The extension risk is removed: there is no `.cpm`, and the manifest is `windhover.toml`. The trademark risk is **accepted**, with these mitigations:
  1. a prominent "CMake+ is an independent project, not affiliated with or endorsed by Kitware" notice in the README, the docs and `wind --version`;
  2. no use of CMake logos or visual identity;
  3. before the first public release, ask Kitware whether they object. Their trademark policy and their answer decide whether to keep the name;
  4. keep the name in one place (product strings, a `WINDHOVER_` prefix), so a forced rename would be a mechanical change, not an architectural one.
- The name also sets a user expectation: "a better CMake". The positioning should say clearly that Windhover is **not** CMake-language compatible, and that it imports existing projects through `wind import cmake` (Doc 10 §10.12).
