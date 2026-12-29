# 15. Hardest Problems and De-risking Spikes

The ranking is by **(probability that it sinks or seriously delays the project) × (cost to fix late)**. Every problem has a spike: the smallest experiment that would change the design if it failed. Each spike is time-boxed, its pass criteria are fixed in advance, and its result is recorded as an ADR.

---

## 1. Consuming vcpkg packages without the user writing CMake

**Why it is hard.**
- The source of truth for "how to use package X" is CMake code: `*Config.cmake` and `*Targets*.cmake`, with generator expressions, `find_dependency` chains and per-config imported locations. Some config files contain arbitrary logic that searches the system.
- vcpkg's `usage` files are prose ([docs](https://learn.microsoft.com/vcpkg/maintainers/handling-usage-files)). pkg-config coverage on Windows is partial. CPS has only just become stable ([CMake 4.3](https://cmake.org/cmake/help/v4.3/release/4.3.html)) and adoption has barely begun.
- Correctness is about more than *include paths*. **Link order**, **per-config library variants** (`fmtd.lib` vs `fmt.lib`), **system libraries** (`ws2_32.lib`, `bcrypt.lib`), **interface defines** (`SPDLOG_FMT_EXTERNAL`, `GLM_FORCE_*`, `BOOST_ALL_NO_LIB`), **compile options** (`/utf-8` demanded by fmt/spdlog consumers), and **runtime DLLs** all matter.
- It is ongoing maintenance: thousands of ports, changing upstream exports.

**What failure looks like.** Builds that compile but fail to link on less-common ports (LNK2019). Worse: they link, but with a mismatched define, which causes ODR violations or runtime crashes (for example `SPDLOG_FMT_EXTERNAL` missing → two copies of fmt). Users fall back to manual entries for every port, and the product's main value disappears.

**Spike S2: package probe on the top-50 ports** (time box: 40 h).
1. Choose 50 ports by popularity (vcpkg download or GitHub dependency statistics), stratified to include Boost components, Qt-lite components (e.g. `qtbase` is too big; include `qtbase` only as a stretch goal), header-only ports, C libraries with DLLs, and ports with interface defines (spdlog, glm, abseil, protobuf, grpc, openssl, curl, sdl2, sfml, assimp, bullet3, freetype, harfbuzz, libpng, zlib, sqlite3, nlohmann-json, catch2, gtest, benchmark, eigen3, opencv4[core], ...).
2. For each: `vcpkg install` on `x64-windows-static-md` and `x64-windows`. Generate the probe project (Doc 9 §9.6) → File API → `ResolvedUsage`.
3. Generate a tiny consumer `.cpp` that calls one function from the library (handwritten per port: about 5 lines each). Compile and link **with flags from `ResolvedUsage` only, using raw `cl`/`link` invocations, not CMake.** Run it in Debug and Release.
4. **Also** build the same consumer with CMake (`find_package` + `target_link_libraries`) and diff the compile and link command lines (normalized).

**Pass:** ≥ 45/50 link and run in both configs and both triplets. Every failure is categorized (probe bug, port bug, needs hints). Probe time for 50 packages ≤ 60 s total (one configure).
**If it fails:** evaluate (a) a hybrid where Windhover generates a CMake *sub-build* for dependency-heavy targets (giving up on CMake-free linking), or (b) stop (Doc 1 §1.6).

---

## 2. Guaranteeing incremental correctness (no stale outputs)

**Why it is hard.** Correctness depends on *complete* input tracking, and some inputs are invisible to normal dependency mechanisms:
- headers found by search order (the shadowing case, Doc 6 §6.5.1, which Make and Ninja both miss);
- environment variables (`CL`, `INCLUDE`);
- tool binaries updated in place;
- files replaced by older copies;
- files modified while the build runs;
- generated files from deleted generators;
- network filesystems and clock skew.
Every one of these has burned real build systems.

**What failure looks like.** A binary that does not match its sources, discovered hours later, "fixed" by `wind clean`, with trust in the tool lost permanently. In a game studio, a QA build with stale code.

**Spike S3: oracle prototype on Ninja** (time box: 30 h).
1. Build the mutation driver (Doc 6 §6.8) against **plain CMake + Ninja first**, before Windhover exists.
2. Run the operators: shadowing header, older-copy replacement, `CL` env var, toolset switch, glob add/remove, crash injection.
3. Record which ones CMake + Ninja gets wrong. Expected: shadowing and older-copy replacement are missed, and `CL` may be missed [Hypothesis].

**Pass:** the harness reliably detects the divergences it was designed to find (meaning the oracle works), and the list of Ninja-missed cases is documented. This defines the exact scope of Windhover's pre-pass and shadow detection, and gives a reusable test asset from day one.

---

## 3. Cache-key completeness and MSVC determinism

**Why it is hard.** A cache returns *someone else's* output for "the same" inputs. Any input missing from the key (an env var, a tool DLL, a response file, a header found via a different path, a `/pathmap` that does not actually map) produces silently wrong binaries that can spread across a team through a shared cache. MSVC's determinism switches are partly undocumented ([Bazel #9466](https://github.com/bazelbuild/bazel/issues/9466)). PDB handling forces `/Z7` or per-object `/Fd` ([sccache README](https://docs.rs/crate/sccache/0.14.0/source/README.md)).

**What failure looks like.** A developer gets a CI-built object that was compiled with different effective inputs: mysterious crashes that only one person can reproduce. Or a cache that is correct but never hits across machines (portable mode fails), which makes it useless.

**Spike S6: MSVC determinism and path mapping** (time box: 25 h).
1. Compile the same 20-TU project in two different directories with `/Z7 /Brepro /experimental:deterministic /pathmap:<root>=X:\src /d1trimfile:<root>`, and link with `/Brepro /PDBALTPATH:%_PDB%`.
2. Compare `.obj`, `.lib`, `.exe` and `.pdb` bytewise; list the differing byte ranges with a PE/COFF/PDB dump.
3. Repeat with clang-cl + lld-link.
4. Check that VS can debug the path-mapped binary with a source-path mapping.

**Pass:** `.obj` and `.lib` are bitwise identical across directories, which makes portable mode viable for compiles. `.exe` identical after normalization. Document exactly what is not identical. **If `.obj` is not identical:** portable mode is restricted to clang-cl, and MSVC uses absolute mode only (canonical-path recipe).

---

## 4. MSVC toolchain discovery and environment capture

**Why it is hard.** Multiple VS instances (Community + Build Tools + Preview), multiple toolsets per instance, multiple Windows SDKs, ARM64 hosts, VS language packs (which localize `/showIncludes`), corporate machines with odd `PATH`s, `vcvarsall.bat` quirks (it fails when `PATH` is too long, and is sensitive to existing environment variables), and new VS major versions that change paths.

**What failure looks like.** "Windhover can't find my compiler" as the first experience. Or worse, it silently picks a different toolset than vcpkg did, and the build fails with LNK2038/LNK1257, or vcpkg dependencies have to be rebuilt.

**Spike S5: discovery matrix** (time box: 20 h).
Script a discovery run (vswhere + captured vcvars) on: a clean VM with only Build Tools; a VM with VS Community + Build Tools + Preview; a German VS language pack; a `PATH` > 4,000 chars; an ARM64 Windows machine (or the Azure ARM64 runner) targeting arm64 and x64. Verify that the captured environment compiles a probe, that the `/showIncludes` prefix is detected, and that the toolset matches the one vcpkg selects when given the generated triplet.

**Pass:** discovery and capture succeed on every matrix cell, with capture time ≤ 3 s cold and ≤ 1 ms warm (cached).

---

## 5. Debug/Release ABI consistency across the project and its dependencies

**Why it is hard.** On MSVC, CRT selection (`/MD` vs `/MDd`), `_ITERATOR_DEBUG_LEVEL`, `/GL`, and toolset versions must agree across every object in a link, *including prebuilt dependencies* whose flags Windhover did not choose. Release-dependency-in-Debug is a frequent request, and is safe only under narrow conditions (Doc 7 §7.8). The linker catches some mismatches (LNK2038 via `/FAILIFMISMATCH`), but not ABI differences from user-defined macros.

**What failure looks like.** LNK2038 walls of text that users cannot interpret. Heap corruption at runtime when a Debug-CRT pointer is freed by a Release-CRT DLL. Users disabling checks to make things link.

**Spike S7: compat reader** (time box: 15 h).
Write a reader for the COFF archive `.drectve` sections and `@comp.id`. Run it over the S2 install trees (both triplets, Debug and Release subfolders) and over deliberately mismatched builds.

**Pass:** it correctly reports `RuntimeLibrary` and `_ITERATOR_DEBUG_LEVEL` for 100% of the static libs in the corpus, detects LTCG objects, and predicts every LNK2038 that a deliberately mismatched link produces, with zero false positives.

---

## 6. Dynamic dependencies for C++ modules

**Why it is hard.** The import graph is known only after scanning. It crosses target boundaries. BMIs are flag-specific and compiler-specific. Scheduling must accept edges discovered mid-build without races or deadlocks. Toolchain support differs (MSVC `/scanDependencies` since 17.2 ([docs](https://learn.microsoft.com/cpp/build/reference/scandependencies)); `clang-scan-deps`; GCC `-fdeps-*`). Retrofitting this into a graph designed for static edges is notoriously painful.

**What failure looks like.** If ignored: a v2 rewrite of the graph and scheduler when users ask for modules. If done naively: nondeterministic "BMI not found" errors, or full rebuilds whenever any module interface changes.

**Spike S8: modules through Ninja dyndep** (time box: 25 h).
Hand-write (or prototype-generate) a `build.ninja` for a 3-target project with 10 named modules across targets, using MSVC `/scanDependencies`, a tiny collator (P1689 → dyndep), and `/ifcOutput`/`/reference` flags. Edit a module interface's implementation-only parts and verify that dependents do *not* rebuild (restat on the collator and on BMIs whose bytes do not change).

**Pass:** correct ordering from a clean build; no-op is a no-op; an implementation-only edit causes no BMI-consumer rebuilds when the BMI is unchanged. This validates Doc 5 §5.3 before the graph code is written.

---

## 7. Generated headers: ordering without races or spurious rebuilds

**Why it is hard.** On the first build, dependencies on generated headers are unknown. A naive full dependency rebuilds everything when any generator reruns, and no dependency at all means race conditions that show up only under parallelism, or a stale copy found on an include path.

**What failure looks like.** Intermittent "cannot open include file 'version.h'" errors on clean CI builds (load-dependent). Or every build recompiling half the project because a generator rewrote an identical file.

**Spike S9: generated-header race stress test** (time box: 10 h).
A project with 5 generators and 200 TUs, where each generator sleeps randomly. Run clean builds 200 times at `-j64` with the order-only + restat design (Doc 5 §5.4), emitted to Ninja. Then run "regenerate with identical output" 20 times.

**Pass:** zero failures across 200 clean builds; zero compiles after identical regenerations; the undeclared-generated-input check (`E2101`) fires for a deliberately undeclared header.

---

## 8. Windows process and filesystem overhead on the hot paths

**Why it is hard.** The no-op and all-cache-hit paths are where Windhover's own overhead is visible (Doc 1, B and C). On Windows, `CreateProcess`, Defender scans, NTFS metadata costs and path limits are a tax that Linux-centric designs underestimate. Every wrapper process (cache launcher, depfile converter) costs real time.

**What failure looks like.** Windhover is measurably slower than CMake + Ninja for no-ops and cache hits, which undermines credibility even when the configure step is faster.

**Spike S1: Windows overhead measurements** (time box: 20 h).
On the reference machine, with Defender on and on a Dev Drive:
- Ninja no-op on synthetic graphs of 1k, 10k and 50k edges;
- `GetFileAttributesExW` vs `FindFirstFileExW` batched enumeration over 5k headers;
- `CreateProcess` + wait for (a) an empty exe, (b) `cl.exe /?`, (c) a wrapper exe that spawns `cl.exe`;
- `/sourceDependencies` JSON parse cost (simdjson vs nlohmann) vs `/showIncludes` filtering in Ninja;
- the Doc 6 §6.4 pre-pass cost.

**Pass:** numbers recorded (they replace the [Estimated] figures in Doc 1). Decision outputs: which dependency format to use under Ninja, whether the pre-pass is on by default, and whether the wrapper cost is ≤ 5% of a typical compile.

---

## 9. IDE integration (Visual Studio F5 debugging, IntelliSense, clangd)

**Why it is hard.** Windows C++ developers live in Visual Studio. MSBuild projects get debugging, IntelliSense, Test Explorer and Hot Reload for free. CMake earned VS integration through years of Microsoft work. A new tool without F5 is a non-starter for many. Generating `.vcxproj` files means re-implementing a large surface area.

**What failure looks like.** Users try Windhover, cannot debug from VS, and leave. Or Windhover spends a year on `.sln` generation instead of its core.

**Spike S10: VS Open Folder** (time box: 15 h).
For a Windhover-built project, generate `.vs/launch.vs.json` and `.vs/tasks.vs.json` (or `CppProperties.json`) plus `compile_commands.json`. Verify in VS 2022: build through tasks, F5 launches the chosen target with the debugger, breakpoints bind (PDB found), and IntelliSense resolves includes. Compare with a "makefile project" `.vcxproj` wrapper (NMake-style `BuildCommandLine = wind build`).

**Pass:** F5 + breakpoints + IntelliSense work through one of the two paths with ≤ 300 lines of generator code. Pick that path for M5.

---

## 10. Crash-consistent persistence and cancellation

**Why it is hard.** Build state must never claim an output is valid when it is not: after Ctrl+C, a power loss, a crashed tool, or Windhover being killed. On Windows, child processes and grandchildren (e.g. `mspdbsrv`) outlive their parents unless they are placed in Job Objects. Partially written outputs look like valid files.

**What failure looks like.** After an interrupted build, the next build skips a truncated object or a half-written PDB, and the link fails in odd ways or produces a broken binary. Or orphaned `cl.exe` processes keep files locked ("cannot open file for writing") until reboot.

**Spike S11: crash-injection harness** (time box: 15 h).
Run the oracle's crash-injection operator: `TerminateProcess` on Windhover at random points (1,000 iterations), and a simulated power loss (a VM snapshot reverted mid-build, 20 iterations), on both executors (Ninja + Windhover state; the native prototype if any).

**Pass:** zero stale outputs accepted after recovery, and zero orphaned processes after a Windhover kill. Log recovery truncates corrupt tails in 100% of the bit-flip/truncation fuzz cases.

---

## Spike summary

| Spike | Problem | Time box | Milestone | Blocks |
|---|---|---|---|---|
| S1 | Windows overhead | 20 h | M0 | Dependency-format decision, pre-pass default |
| S2 | Package probe, top 50 | 40 h | M0 | **Go/no-go** |
| S3 | Oracle prototype on CMake + Ninja | 30 h | M0–M1 | M2 correctness work |
| S4 | vcpkg triplet/ABI stability across 2 machines and 2 checkout paths | 10 h | M0 | Triplet generation rules |
| S5 | MSVC discovery matrix | 20 h | M1 | M1 acceptance |
| S6 | MSVC determinism / path mapping | 25 h | M0 | Portable cache mode |
| S7 | Compat reader (`.drectve`) | 15 h | M2 | Release-in-Debug opt-in |
| S8 | Modules through dyndep | 25 h | M2 (design validation) | Graph design freeze |
| S9 | Generated-header stress | 10 h | M2 | Order-only design |
| S10 | VS Open Folder F5 | 15 h | M4–M5 | IDE path choice |
| S11 | Crash injection | 15 h | M2 | State log design |

The M0 budget (80 h) covers S1 and S2 in full plus first passes of S4 and S6. S4 and S6 finish in M1. The remaining spikes run inside their milestones, and their hours are included in the milestone estimates of Doc 12.
