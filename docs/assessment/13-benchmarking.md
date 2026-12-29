# 13. Benchmarking Methodology

## 13.1 Principles

- Benchmarks exist to **test the hypotheses in Doc 1 §1.2–1.3**, not to produce marketing numbers. Every goal (§13.6) names the hypothesis it tests.
- Compare like with like: **identical compiler build, flags, dependency versions, hardware and configuration.** Any flag Windhover adds by default (`/Z7`, `/Brepro`, `/Gy`) is also set in the baselines. Otherwise the benchmark measures defaults, not tools. There is a separate "default vs default" table, clearly labeled, because defaults matter to users too.
- Correctness is measured in the same run: binary hashes under deterministic flags, plus the project's test suite.

## 13.2 Baselines

| ID | Toolchain | Notes |
|---|---|---|
| B-CD | **Default CMake:** the VS generator (and separately Ninja) with CMake's default flags (`/Zi` shared PDB), no cache, no PCH, no unity, link.exe defaults | What most projects use; the baseline for the "a lot faster than CMake" goals (Doc 18 §18.5) |
| B-CN | CMake (latest) + Ninja (same version Windhover vendors), Ninja Multi-Config | Flags matched to Windhover (CMP0141 `Embedded` for `/Z7`) |
| B-CNS | B-CN + sccache as `CMAKE_CXX_COMPILER_LAUNCHER` | For cache scenarios |
| B-CNC | B-CN + ccache (MSVC support) | For cache scenarios |
| B-MSB | MSBuild via the CMake VS generator (`-G "Visual Studio 17 2022"`) **and**, where the project has one, its native `.sln` | `/m` + `/MP` as the project ships them; also a matched-flags run |
| F-N | Windhover with NinjaExecutor | |
| F-NC | Windhover + its own cache (from M5) | |
| F-S | Windhover + sccache backend (M3) | |
| F-X | Windhover NativeExecutor (only if gate G1 passes) | |

## 13.3 Scenarios

| # | Scenario | Definition | Tests hypothesis |
|---|---|---|---|
| 1 | Clean build | Delete the build dir (keep the vcpkg installed tree and the cache disabled) → build all | Tool overhead < 5% (Doc 1, A) |
| 2 | No-change build | Build twice; time the second | No-op parity (C) |
| 3 | Single source edit | Append a comment-changing token to one `.cpp` in a leaf target, and separately in a core library | Linker dominance (D) |
| 4a | Widely included header edit | Edit a header included by ≥ 50% of TUs (chosen per project by dependency counts) | Compiler-dominated (E) |
| 4b | Narrowly included header edit | Edit a header included by ≤ 5 TUs | (F) |
| 5 | Large project | Scenarios 1–4 on the large-tier project | Scaling of overhead |
| 6 | Parallel scaling | Scenario 1 at `-j` 1, 2, 4, 8, 16, 32 (and logical-core count) | Scheduler, memory pools |
| 7 | Repeated builds | 20 × (scenario 3 + build) in a loop | Steady-state stability, log growth |
| 8 | Debug and Release | Every scenario in both configs; also switching between them | Config isolation |
| 9 | Cache hits and misses | (a) cold cache clean build; (b) warm cache clean build (all hits); (c) warm cache + 10% of sources modified; (d) cache on a different checkout path (portable mode) | Cache value and overhead (B) |
| 10 | Configure time | (a) first configure with a cold vcpkg binary cache; (b) warm vcpkg binary cache, fresh build dir; (c) re-configure after a manifest/`CMakeLists.txt` edit that adds one source | Configure is the largest tool-owned win (G, H, I) |
| L | Link strategy matrix | Scenario 3 with link.exe `/INCREMENTAL`, `/DEBUG:FULL` non-incremental, `/DEBUG:FASTLINK`, lld-link; `/Z7` vs `/Zi` | Doc 8 §8.4 default choice |
| P | Branch switch | `git checkout` between two commits that differ in about 30 files | Change detection cost (Doc 6 §6.4) |

## 13.4 Metrics

| Metric | How measured |
|---|---|
| Wall-clock time | `QueryPerformanceCounter` around the full command, including Windhover's own resolve phase. Ninja-only timing is reported separately. |
| Configure time | Time to a ready-to-build state (CMake: configure + generate; Windhover: resolve + plan) |
| CPU utilization | ETW (`wpr` profile with the CPU usage provider) or the job's accumulated CPU time / (wall × cores); the build runs inside a Job Object for accounting |
| Peak memory | Job Object `PeakJobMemoryUsed` (whole tree), plus Windhover's own peak working set |
| Disk I/O | Job Object I/O counters (`IO_COUNTERS`): read/write bytes and operations |
| Compiler and linker invocations | Count of process launches by image name (Job Object / ETW process events) |
| Cache hit rate | Tool-reported, cross-checked against invocation counts |
| Output correctness | (1) BLAKE3 of every final binary under deterministic flags, compared across tools and runs; (2) the project's test suite passes; (3) for incremental scenarios, compared with a clean build (oracle method, Doc 6 §6.8) |
| Windhover overhead breakdown | Built-in profiler: resolve, plan, pre-pass, Ninja load, stat, spawn and cache time |

## 13.5 Protocol

- **Hardware:** one dedicated reference machine, specification published (CPU model, cores/threads, RAM, storage model, filesystem: NTFS and, separately, a Dev Drive/ReFS volume). A second, laptop-class machine for scaling sanity checks.
- **OS state:** Windows version and build recorded; power plan "High performance"; background updates paused; **Defender state recorded** (real-time protection on/off, Dev Drive performance mode, exclusions: none by default). Full runs repeat in two Defender states: default on, and Dev Drive performance mode.
- **Cold vs warm OS file cache:** cold = after `RAMMap -Et` (empty standby list; needs admin on the *benchmark* machine only) or a reboot; warm = after one untimed run.
- **Repetitions:** N = 10 per scenario (N = 5 for scenarios taking more than 10 minutes). Report the **median** and spread (min, max, IQR). Discard nothing silently: outliers are flagged and kept.
- **Order:** tools interleaved per repetition (ABAB…), to spread thermal and background drift.
- **Versioned scripts:** `bench/harness/` (a Python driver, with the scenario definitions in TOML). Results are written as JSON with full environment metadata, committed per release under `bench/results/<version>/<machine>.json`.
- **Reproducibility:** every project is pinned to a commit. Its vcpkg baseline is pinned. The vcpkg binary cache for "warm" scenarios is pre-populated by an untimed run.

## 13.6 Projects

Selection criteria: builds on Windows with MSVC; uses vcpkg dependencies (or can be built with them); a mix of header-heavy and source-heavy code; three size tiers. **Each choice must be confirmed at benchmark-setup time** (current Windows build instructions, vcpkg usage); this list is a starting proposal.

| Tier | Project | Why | Character |
|---|---|---|---|
| Small (~20–60 TUs) | **Dear ImGui** example app (GLFW + OpenGL3 backend) | Tiny, popular in game development, vcpkg `glfw3`, very common as a first project | Source-heavy, few headers |
| Small (~50–100 TUs) | **nlohmann/json** unit tests | Extreme header-heavy case (one huge header included everywhere); stresses compile time, not the tool | Header-heavy |
| Medium (~300–600 TUs) | **SuperTux** | A real game; CMake; Windows builds use vcpkg (verify current instructions) | Mixed |
| Medium (~500+ TUs) | **Cataclysm: DDA** | Windows build documented with vcpkg + MSBuild, so it provides a native MSBuild baseline; heavy templates | Header-heavy, long compiles |
| Large (~1,000+ TUs) | **The Battle for Wesnoth** | Windows build with vcpkg (Boost, SDL2, …); Boost-heavy | Header-heavy, large dependency set |
| Large, scale only (3,000+ TUs) | **LLVM** (a subset of targets: `clang`, `lld`) | A pure scale test of graph and no-op overhead; no vcpkg dependencies needed | Source-heavy, very large graph |
| Synthetic | **Generated project** (Windhover's own generator): N targets × M TUs × K headers with controllable fan-out | Isolates tool overhead without compiler cost (empty TUs); scales to 50k edges | Synthetic |

**Porting cost:** each project needs a `windhover.toml`. Use `wind import cmake` (Doc 10 §10.12), then review it by hand. Porting is also a test of the migration path. Record the hours spent per project.

## 13.7 Initial performance goals (targets to validate, not promises)

The goals against default CMake (B-CD) are in Doc 18 §18.5. The table below covers parity and overhead against the tuned baselines.

| Goal | Target | Tied to | Tag |
|---|---|---|---|
| G-noop | No-op (scenario 2) ≤ 1.25× B-CN, and ≤ 150 ms absolute for the medium tier | Doc 1 C: tool-only cost; Ninja is the floor | [Hypothesis] |
| G-clean | Clean build (1) ≤ 1.03× B-CN with matched flags | Doc 1 A: tool overhead ~3% | [Hypothesis] |
| G-edit | Single source edit (3) ≤ 1.05× B-CN with matched link strategy; ≤ 0.7× **default** CMake configuration, through better link defaults | Doc 1 D: linker dominates | [Hypothesis] |
| G-cfg-warm | Configure with a warm vcpkg binary cache (10b) ≤ 0.2× B-CN | Doc 1 H: the largest tool-owned win | [Hypothesis] |
| G-cfg-re | Re-configure after adding a source (10c) ≤ 0.5 s on the medium tier | Doc 1 I | [Hypothesis] |
| G-allhit | All-hit clean build (9b) ≤ 1.0× B-CNS with F-S; ≤ 0.7× B-CNS with F-NC (link caching) | Doc 1 B | [Hypothesis] |
| G-msb-noop | No-op ≤ 0.3× B-MSB | Doc 1 C vs MSBuild | [Hypothesis] |
| G-mem | Windhover's own peak memory ≤ 150 MB for the large tier | Graph SoA design | [Estimated: ~200 B/action, ~100 B/artifact, plus interned strings] |
| G-correct | Zero output differences against clean builds in every incremental scenario; all test suites pass | Ground Rule 5 | Gate (not a performance goal) |

A goal that is missed is reported with its profiler breakdown and either fixed or explained. A missed goal is a finding, not something to tune away.
