# 1. Executive Assessment

## 1.1 Summary

The proposal bundles two products:

1. **A faster build executor than Ninja.** On the projects this tool targets (50–500 translation units), this product has almost no room to win. Ninja's scheduling and no-op overhead is already a small fraction of build time. Wall-clock time is dominated by `cl.exe`, `link.exe` and, on first configure, vcpkg dependency builds. No amount of work on scheduler or graph-loading speed moves those numbers.
2. **A simpler, more correct and better-integrated front end for C++ on Windows.** This means a declarative manifest instead of the CMake language, first-class MSVC toolchain handling, first-class vcpkg handling, correct Debug/Release semantics, and an inspectable cache with good diagnostics. Here there are **real gaps**. MSBuild is tied to Visual Studio. CMake's configure step on Windows with vcpkg is slow and opaque. Meson, xmake and build2 are credible but not MSVC-and-vcpkg-first. Getting a correct, cache-friendly MSVC configuration (`/Z7`, path mapping, PDB placement, `_ITERATOR_DEBUG_LEVEL` consistency) takes expert knowledge that every team re-derives on its own.

**Recommendation: NARROW SCOPE, then GO,** subject to the conditions in §1.6. Build product 2. For v0.x–v1.0, use Ninja as the execution backend, generated from our own build graph, and do not build product 1. Keep the graph model ours, so that a native executor can replace Ninja later if benchmarks show a measurable, specific reason. Treat "CMake removal" as "CMake confined to dependency land": consuming vcpkg packages without ever running CMake is not achievable at acceptable correctness today (see §1.4 and Doc 9).

**On "a lot faster than CMake" (owner goal):** this is achievable, but not through a faster executor. It comes from (1) near-instant configure, (2) fast-by-default settings that most CMake projects never enable (`/Z7` + cache, lld-link, adaptive unity, PCH suggestions), and (3) things CMake cannot express well: early cutoff, import-library cutoff, link caching and a team cache on by default. Against a typical CMake project the expected gains are large. Against an expert-tuned CMake + Ninja + sccache setup they are modest outside configure. Doc 18 is the speed strategy, with targets tagged as hypotheses.

## 1.2 Where build time actually goes

The analysis assumes a **reference project**: 300 C++ TUs, game or app style, MSVC 19.4x, 16 logical cores, NVMe SSD, Windows 11 with Defender real-time protection on, and 15 vcpkg dependencies (for example fmt, spdlog, glm, glfw, imgui, sdl2, nlohmann-json, zlib, libpng, freetype, boost-container, catch2, openal-soft, yaml-cpp, tracy).

### Per-unit cost assumptions [Estimated]

| Quantity | Value used | Reasoning |
|---|---|---|
| Debug compile of one TU | 1.5 s (range 0.5–5 s) | Heavy STL and third-party headers. Front-end time on MSVC for a TU that pulls in about 100–300 kLOC after preprocessing is typically 1–3 s without PCH, and 0.3–1 s with a good PCH. |
| Release compile of one TU (`/O2`) | 2.5 s | Optimization roughly doubles back-end time compared with Debug for typical code. |
| `cl.exe` process start (load `c1xx.dll`, `c2.dll`, `mspdbcore.dll`) | 30–100 ms | DLL loading plus Defender's first-touch scanning of the image. This number is unverified (Doc 0, item 2) and is measured in spike S1. |
| `CreateProcess` alone | 2–10 ms | Typical NT process creation, one to two orders of magnitude above `fork`/`exec` on Linux. Unverified. |
| `stat` per file (`GetFileAttributesExW`, warm cache) | 5–20 µs | Measured in spike S1. |
| Ninja graph load (300 TUs, ~1k edges, `.ninja_deps` covering ~3k headers) | 10–50 ms | Ninja is designed so that load and stat are the only no-op costs ([Martin, AOSA](https://aosabook.org/en/posa/ninja.html)). The edge count is about 30× smaller than the Chromium graph Ninja was designed for. [Measured/Cited for design intent; Estimated for the number] |
| Debug link, `/DEBUG:FULL`, 300 objs + 15 libs | 4–15 s | Dominated by PDB generation. |
| Debug link, `/INCREMENTAL` hit | 0.5–3 s | |
| Debug link with lld-link | Often 2–5× faster than link.exe on PDB-heavy links | [Hypothesis]. Common reports, but workload-dependent. Benchmark scenario L. |

### Time breakdown per scenario [Estimated]

All "tool" figures assume Ninja as the executor and an already-configured tree.

| Scenario | Compiler | Linker | Build-tool overhead (graph load, dep check, stat, spawn) | Who owns the wall clock |
|---|---|---|---|---|
| **A. Clean Debug build** (no cache) | 300 × 1.5 s / 16 ≈ **28 s** | 6 s | Load and stat < 0.1 s. Spawn: 300 × ~60 ms / 16 ≈ 1.1 s | Compiler ~80%, linker ~17%, tool ~3% |
| **B. Clean build, all cache hits** | ~0 | 6 s (links are rarely cached) | Cache lookups 300 × 20–80 ms / 16 ≈ 1–1.5 s; spawn ≈ 1 s | **Linker dominates.** Tool overhead becomes about 25% of the remainder. |
| **C. No-change build** | 0 | 0 | Graph load + stat ≈ 30–100 ms, plus regeneration check | **100% tool.** Absolute numbers are small with Ninja. With MSBuild across 10–30 projects, typically several seconds [Hypothesis]. |
| **D. One `.cpp` edited** | 1.5 s | Full link 6 s / incremental 1 s | < 0.2 s | **Linker dominates** unless incremental linking or lld-link is used |
| **E. Widely included header edited** (~200 TUs) | ≈ 19 s | 6 s | ≈ 0.8 s | Compiler |
| **F. Narrowly included header** (~5 TUs) | ≈ 1.5–3 s (one parallel wave) | 6 s | < 0.2 s | Linker |
| **G. First configure** (vcpkg manifest install, cold binary cache) | 15 ports × Debug + Release builds ≈ **5–40 min** | (inside vcpkg) | CMake configure + `try_compile` probes: 10–60 s | **vcpkg dominates**, by orders of magnitude |
| **H. First configure, warm vcpkg binary cache** | 0 | 0 | vcpkg restore 5–30 s + CMake configure 5–30 s | **Configure overhead dominates.** This is a real tool-overhead scenario. |
| **I. Re-configure** (a `CMakeLists.txt` edited) | 0 | 0 | 2–15 s on Windows | Tool (CMake) |

The reasoning behind scenario G: vcpkg builds each port's Debug and Release configurations by default ([triplet docs](https://learn.microsoft.com/vcpkg/users/triplets)). Ports such as Boost components, freetype or SDL2 each take tens of seconds to minutes per configuration on MSVC.

### What this means

1. **Build-tool overhead matters in four places:** first configure with a warm binary cache (H), re-configure (I), no-op and tiny edits *when measured against MSBuild* (C), and all-cache-hit builds where spawn and lookup costs remain (B). Ninja's own no-op cost is not one of them at this project size.
2. **Everywhere else, the only levers are doing less compiler and linker work.** That means avoiding false rebuilds, caching, PCH, unity builds, link strategy (`/INCREMENTAL`, `/DEBUG:FASTLINK`, lld-link), and smaller dependency fan-out. None of these requires a new executor. **All of them are available to CMake + Ninja today,** if the user knows how to configure them.
3. **The configure step is the largest tool-owned cost.** CMake's configure time on Windows is driven by `try_compile` (each probe spawns MSBuild or Ninja plus `cl.exe`), by the vcpkg toolchain file running `vcpkg install`, and by `find_package` evaluating every exported `*Config.cmake`. A tool that caches toolchain probes and package resolution, keyed by content, can plausibly make H and I near-instant (< 1 s) [Hypothesis]. **This is the largest realistic speed win.**
4. **Linking is the dominant cost of the inner loop (D, F).** A tool that picks the right link strategy per configuration by default (incremental linking on in Debug, lld-link where compatible, `/DEBUG:FASTLINK` opt-in with its trade-offs stated) beats a naive CMake setup [Hypothesis]. Against an expert-tuned CMake setup it gains nothing, because the expert set the same flags.

## 1.3 What Windhover can realistically win on, and what it cannot

| Claim | Verdict | Basis |
|---|---|---|
| "Faster scheduler than Ninja" | **Reject** for this project size | Ninja overhead is < 5% in A–F [Estimated, §1.2] |
| "Faster no-op than Ninja" | **Reject.** Parity is the goal, not a win | Ninja was designed specifically for no-op speed ([AOSA](https://aosabook.org/en/posa/ninja.html)) |
| "Faster no-op than MSBuild" | **Plausible** | MSBuild re-evaluates project files and walks targets for each project [Hypothesis] |
| "Faster configure than CMake (with vcpkg)" | **Plausible, and the largest win** | No CMake-language interpretation; content-keyed probe cache; resolution reused across configs [Hypothesis] |
| "Faster inner loop through better defaults" | **Plausible against default CMake; modest against expert CMake** (import-lib and early cutoff are things CMake + Ninja cannot do) | Link strategy, `/Z7` + cache, cutoff, adaptive unity (Doc 18) [Hypothesis] |
| "Faster clean builds through caching" | **Same as CMake + sccache.** Better only if the cache covers links and custom steps | sccache caches compiles only |
| "More correct incremental builds than Ninja" | **Marginal but real** | Ninja's "input newer than output" rule misses inputs that are replaced by older-mtime files (Doc 6 §6.4). The environment is not part of Ninja's command hash. |
| "Simpler project files" | **Yes, the main value** | Declarative TOML vs a Turing-complete language |

## 1.4 The hardest single fact: CMake does not leave the workflow

Every vcpkg port is built by a `portfile.cmake`. Almost every port exports a CMake config package (`<Pkg>Config.cmake` plus `<Pkg>Targets*.cmake`) that describes include directories, link libraries, compile definitions and per-configuration `IMPORTED_LOCATION_<CONFIG>`. vcpkg's `usage` files are plain text written for humans ([Microsoft Learn](https://learn.microsoft.com/vcpkg/maintainers/handling-usage-files)), not machine-readable metadata. pkg-config `.pc` files exist for only a subset of ports, and are often incomplete on Windows. CPS, the machine-readable successor, became stable only in CMake 4.3 ([release notes](https://cmake.org/cmake/help/v4.3/release/4.3.html)) and will take years to spread through vcpkg ports.

**Decision.** Windhover resolves packages with a **one-shot CMake probe**. It generates a tiny CMake project that calls `find_package` for the requested packages and dumps the resolved `INTERFACE_*` properties per configuration, through `file(GENERATE)` with generator expressions. The result is cached and keyed by the vcpkg package ABI hashes. CMake runs only when the installed dependency set changes, never during normal builds. Native readers for CPS and pkg-config are used where they exist, and they are validated against the probe in CI (Doc 9). vcpkg already downloads its own CMake, so this adds no new prerequisite.

## 1.5 Decisions taken in this assessment

| # | Decision | Alternative rejected | Why |
|---|---|---|---|
| D1 | **The build graph is ours. The executor is Ninja (vendored, pinned) through v1.0.** A native executor is a post-1.0 decision gate. | Writing a native executor in v0.x | Ninja is Apache-2.0, proven, already supports pools, `restat`, `dyndep` ([manual](https://ninja-build.org/manual.html)) and `-t msvc -e` environment blocks. A native executor costs about 300–500 h for ≤ 5% gain [Estimated]. |
| D2 | **No daemon in v1.** | Bazel/Buck2-style server | Gains at this size are tens of milliseconds. Staleness risk is high on Windows. Doc 2, assumption 3. |
| D3 | **CMake confined to dependency resolution (probe), with the result cached.** | Parsing `*Targets.cmake` natively as the primary path | The CMake language is Turing-complete, and generator expressions are pervasive in exports. |
| D4 | **Action cache = local CAS + action cache keyed per Doc 7, protocol-compatible with Bazel REAPI.** Shipped after the skeleton. | Inventing a remote protocol; or sccache only | REAPI servers already exist (bazel-remote, BuildBuddy, buildbarn). Doc 7 §7.10. |
| D5 | **`/Z7` is the default debug-info format for cacheable objects.** `/Zi` is supported only with a per-object `/Fd`. | `/Zi` shared PDB (MSVC default) | A shared PDB is not cacheable ([sccache README](https://docs.rs/crate/sccache/0.14.0/source/README.md); [Mozilla bug 1318370](https://bugzilla.mozilla.org/show_bug.cgi?id=1318370)). |
| D6 | **Name: Windhover (owner decision). CLI `wind`, manifest `windhover.toml`, no `.cpm` extension.** | A different name | It was CMake+ until December 2026, which carried a trademark risk (Doc 2, assumption 8). `.cpm` is dropped because it collides with CPM.cmake. |
| D7 | **Design the graph for modules (dyndep) from day 1. Ship module support after v1.0.** | Retrofitting later | Doc 2, assumption 6; Doc 5 §5.3. |
| D8 | **Error handling: `std::expected` for expected failures, exceptions only for programming errors and out-of-memory.** | Exceptions everywhere | Doc 11 standards. |

## 1.6 Go conditions

Proceed past the walking skeleton (Doc 12, M1) only if all of the following hold:

1. **Package resolution spike (S2) passes.** The CMake-probe approach produces correct include, define and link sets for at least 45 of the 50 most-used vcpkg ports, on x64-windows and x64-windows-static-md, in Debug and Release. "Correct" means each test program links and runs. The remaining ones have a documented manual override path. **Status:** batch 1 passed 33/33 ports with no hints on both triplets ([S2 report](../spikes/s2-package-probe.md)); the 50-port target and the heavy ports are still to run.
2. **Ninja-backend parity (S1).** No-op time for the reference project is within 1.25× of hand-tuned CMake + Ninja, including our own regeneration check. Single-file-edit time is within 1.05×.
3. **The rebuild oracle (Doc 6 §6.8) runs in CI from M2 onward** and has zero known stale-output bugs at every milestone exit.
4. **The owner's own projects are the first users,** and at least one of them builds daily on the tool before v0.3.
5. ~~Before any public release, the trademark mitigations for the name CMake+ are in place~~ (settled by the rename to Windhover; Doc 2, assumption 8).

**No-go or stop triggers:**
- S2 fails, meaning packages need per-port hand-written metadata for most ports. The product then degenerates into maintaining a parallel port registry, which a 1-person team cannot sustain.
- The owner's real pain turns out to be compile time, not configuration. Then "Plan Zero" below solves it in days, not years.

## 1.7 Plan Zero: the baseline this project must beat

Before writing Windhover code, spend about one day on the reference project. This both measures the opportunity and provides the baseline for Doc 13.

- CMake ≥ 3.25 presets + Ninja Multi-Config, `CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded` (`/Z7`, policy CMP0141), and sccache as `CMAKE_CXX_COMPILER_LAUNCHER`.
- `target_precompile_headers` and `UNITY_BUILD` on the heaviest targets.
- lld-link for Debug (`-DCMAKE_LINKER=lld-link`) if it works, `/INCREMENTAL` otherwise.
- vcpkg binary caching to a local file share. Manifest mode with a pinned baseline.
- The repository on a Dev Drive with Defender performance mode. Microsoft claims up to 30% on build times, which is a vendor benchmark ([Windows blog](https://blogs.windows.com/windowsdeveloper/2023/06/01/dev-drive-performance-security-and-control-for-developers/)) [Measured/Cited, vendor]. Note that creating a Dev Drive needs admin rights, so the tool can recommend it but cannot set it up.

If Plan Zero removes the pain, the remaining justification for Windhover is simplicity and correctness, not speed. That is a legitimate product, but a smaller one, and the roadmap in Doc 12 is sized for it.

## 1.8 Scope under the stated assumptions, and how it changes

| | 1 dev part-time (base case) | 3 devs full-time |
|---|---|---|
| v1.0 scope | MSVC + clang-cl on Windows; Clang/GCC on Linux; Ninja executor; local action cache; REAPI cache *client* (read-only by default); vcpkg; `compile_commands.json`; VS Code/CLion via compile DB; VS "Open Folder" | Base case + native executor (if gate G1 passes), macOS, C++ modules (MSVC + Clang), Visual Studio `.sln` generation, Conan |
| v1.0 date | ~29–33 months (1,900 h incl. contingency and the Doc 18 speed work) | ~10–12 months (extended scope) |
| Biggest risk | Owner time; vcpkg resolution maintenance | Scope creep into the executor or daemon |

## 1.9 Recommendation

**Narrow scope, then go.** Build a declarative, MSVC- and vcpkg-first C++ build front end. It owns the project model, build graph, toolchain detection, package resolution, cache and diagnostics. It executes through Ninja and confines CMake to a cached dependency probe. Market it on simplicity, correctness and **measured** speed against CMake: near-instant configure, fast-by-default builds, and team caching (Doc 18). Do not claim a faster executor than Ninja. Revisit a native executor and a daemon only after v1.0, and only if benchmarks show a specific overhead Ninja cannot remove. Decide by the conditions in §1.6. If spike S2 fails, stop, and contribute presets and templates to the CMake ecosystem instead.
