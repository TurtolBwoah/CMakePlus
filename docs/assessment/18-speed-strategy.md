# 18. Speed Strategy: How CMake+ Gets a Lot Faster Than CMake

The owner's goal: **simple, nice, useful, and a lot faster than CMake.** This document turns "a lot faster" into concrete levers, says which ones are realistic, and ties each to the time breakdown in Doc 1 §1.2. Correctness still comes first (Ground Rule 5). Every lever below must pass the rebuild oracle before it ships.

## 18.1 What "faster than CMake" actually means

CMake itself does not compile anything. It *configures*, then Ninja or MSBuild runs the compiler. "Faster than CMake" therefore has three distinct meanings, and the answer differs for each:

| Comparison | Where the time goes | Can CMake+ be **a lot** faster? |
|---|---|---|
| **Configure / re-configure** (CMake's own work) | CMake language evaluation, `try_compile` probes, `find_package`, vcpkg install checks (Doc 1, H and I) | **Yes, by a large factor.** This is CMake's own overhead, and CMake+ can mostly eliminate it [Hypothesis: 25–300×, §18.5]. |
| **Builds vs a *typical* CMake project** (default flags: `/Zi` shared PDB, no cache, no PCH, no unity, link.exe defaults) | Compiler and linker work that nobody configured away | **Yes, often 2–5× on clean builds and 1.5–3× on edits** [Hypothesis]. Most projects never turn on the features that do this, and CMake+ turns them on by default and automatically. |
| **Builds vs an *expertly tuned* CMake + Ninja + sccache** | The same compiler and linker work, already minimized | **Only modestly,** through features CMake cannot express well: early cutoff, link caching, adaptive unity, automatic PCH, team cache by default (§18.2). Raw executor speed gives nothing here: Ninja is already the floor. |

**The honest pitch:** "CMake+ configures almost instantly, and gives you the build speed of an expert-tuned CMake setup without you having to know how, plus some tricks CMake can't do."

## 18.2 Speed levers, ranked by expected impact

| # | Lever | Scenario it speeds up (Doc 1) | vs default CMake | vs tuned CMake | Tag | Correctness risk | When |
|---|---|---|---|---|---|---|---|
| L1 | **Instant configure** | H, I, and the start of every build | 25–300× | 25–300× | [Hypothesis] | Low | M1–M2 |
| L2 | **Team cache on by default** (CI writes, developers read) | A, E, branch switches, `git pull` | Clean build → restore + link | Same as sccache with a shared backend, *plus* link caching | [Hypothesis] | Medium (Doc 7 guardrails) | M5 (sccache shared backend from M3) |
| L3 | **Faster links by default** (lld-link, import-lib cutoff, link cache) | D, F (the inner loop) | 1.5–4× on Debug edits | 1–2× | [Hypothesis] | Low | M3 |
| L4 | **Early cutoff on identical outputs** | D, F, generated files | Avoids relinks after comment, whitespace or no-op edits | CMake + Ninja cannot do this for objects | [Hypothesis] | Low (deterministic flags) | M3 |
| L5 | **Adaptive unity builds** | A (clean), E | 2–4× on clean builds | Same as CMake `UNITY_BUILD`, but edits stay fast | [Hypothesis] | **Medium**: semantic changes (§18.6) | M3 (opt-in), default for new projects |
| L6 | **Automatic PCH** (suggest + one-click; stdlib PCH) | A, D, E | 1.3–3× on compile time | Same as a well-chosen manual PCH | [Hypothesis] | Medium (§18.6) | M3 suggest; M5 stdlib PCH |
| L7 | **`import std`** (cached std module per toolchain) | A, D, E | Large compile-time savings for STL-heavy code | Same, but without the setup work | [Hypothesis; verify Microsoft's published numbers] | Low, but needs source changes | Post-M5 / with modules |
| L8 | **Lean hot path** (native executor, in-process cache, ReFS block-clone restores) | B, C | Matters for all-hit and no-op paths | 1.1–1.5× on all-hit builds | [Hypothesis] | Low | Gate G1, moved to M3 |
| L9 | **Dependency builds avoided** (shared vcpkg binary cache, stable triplets, release-only deps opt-in) | G | Minutes → seconds after the first CI run | Same | [Estimated] | Low | M2 |
| L10 | **Smarter scheduling** (critical path, memory-aware link pools) | A (LTCG, large links) | 5–15% on clean Release builds | 5–15% | [Hypothesis] | Low | With the native executor |
| L11 | **Build-cost reports** (`cmakeplus report`: worst headers, worst TUs, PCH candidates) | All | Users fix their own bottlenecks | Same | — | None | M3 |
| L12 | **Distributed compilation** (integrate, do not build) | A | Scales with machines | Same as FASTBuild / sccache-dist | — | Medium | Post-1.0 |

### L1: Instant configure

- No CMake language. The manifest is parsed in milliseconds (toml++). The derived graph is stored in `graph.bin` and reused when the manifest-set hash matches (Doc 3 §3.4).
- **No `try_compile` per project.** Toolchain capability probes run once *per toolchain* on the machine and are shared by every project and worktree (`%LOCALAPPDATA%\cmakeplus\toolchains`, Doc 8 §8.1).
- **Package resolution cached by vcpkg ABI hash, machine-wide** (Doc 9 §9.6). A second project using the same `fmt` build pays nothing.
- vcpkg runs only when the dependency inputs hash changes (Doc 9 §9.4).
- **Target:** ≤ 200 ms from `cmakeplus build` to the first compile on a warm machine for the medium tier, vs 5–60 s for CMake configure + generate with vcpkg [Hypothesis; benchmark scenario 10].

### L2: Team cache on by default

The biggest real-world speedup for teams is not building things a colleague or CI already built.
- `cmakeplus init` writes a `[cache]` section with a commented-out remote URL. Once a team sets one, it is **on by default** for every developer: read-only for developers, read-write for CI (Doc 7 §7.10).
- With `/Z7` and deterministic flags as defaults (Doc 8 §8.5), hit rates across machines can be high, provided the team builds at a canonical path or portable mode works (spike S6).
- Covers compiles, archives and Release links (sccache covers compiles only).
- Until our own cache lands (M5), CMake+ configures sccache with a shared backend automatically (M3).
- **Expected effect:** after `git pull` with CI ahead of you, a clean build becomes "download objects + link" [Hypothesis: 5–20× on clean builds when the hit rate is above 90%].

### L3: Faster links by default

Linking dominates the inner loop (Doc 1, D and F).
- **lld-link by default in Debug** when the capability probe passes (the project links and the PDB loads in the VS debugger). Otherwise link.exe with `/INCREMENTAL`. The benchmark scenario L confirms the choice per machine and the result is recorded [Hypothesis: lld-link 2–5× faster than link.exe on PDB-heavy full links].
- **Import-library cutoff:** editing a `.cpp` inside a DLL does not relink that DLL's consumers when its exported interface is unchanged (Doc 5 §5.11). In game projects split into many DLLs, this removes most relinks.
- **Release link caching** (Doc 7 §7.1).
- `/DEBUG:FASTLINK` remains a documented opt-in, with its trade-offs.

### L4: Early cutoff on identical outputs

With `/Brepro` (or `/experimental:deterministic`) objects are byte-identical when the code is semantically unchanged at the object level (comments, whitespace, reordering of unused declarations in a header). CMake+ compares output content after each compile and **skips the downstream archive and link** when an object did not change. Under the Ninja executor this needs a small wrapper that preserves the old mtime for identical outputs plus `restat = 1` (Doc 5 §5.13). Under the native executor it is automatic.

### L5: Adaptive unity builds

Unity builds (concatenating many `.cpp` files into one TU) cut clean-build time sharply, because headers are parsed once per chunk instead of once per file. They hurt edits, though: changing one file recompiles its whole chunk. CMake+ makes them adaptive:
- **Files you are working on are automatically isolated** into their own TU. "Working on" means modified in the git working tree, or edited since the last build. Clean builds stay unity-fast and edits stay single-file fast. (FASTBuild has a similar "isolate writable files" idea [needs verification].)
- Chunk boundaries are stable when files are added (Doc 6 §6.6).
- The isolation set is recorded in the build state and is part of each unity file's content, so the build stays deterministic and oracle-checkable: the oracle compares against a clean build with the same isolation set.
- **Defaults:** on for projects created with `cmakeplus init`. Off for imported projects, where `cmakeplus check --unity` tests whether the code is unity-safe first (§18.6).

### L6: Automatic PCH

- **Suggest mode (default):** from the recorded header dependencies of every TU, CMake+ finds the external headers (STL, SDK, vcpkg) that most TUs of a target include. `cmakeplus report --pch` lists them with their estimated savings. `cmakeplus pch --apply <target>` writes a `pch.h` into the repository and sets `pch = ...` in the manifest. The user sees exactly what changed.
- **Standard-library PCH (opt-in, `std_pch = true`):** a precompiled header of the standard headers the target uses, shared machine-wide per toolchain and flags. It needs no source changes. It is opt-in because code that `#define`s certain macros in a source file *before* including STL headers would change meaning. A lint (`cmakeplus check --std-pch`) scans for such defines first.
- **Never automatic and silent:** a force-included header can change program meaning, so it must be the user's explicit choice (correctness first).

### L7: `import std`

The standard library as a module compiles faster than textual includes for STL-heavy code. MSVC supports `import std;` in C++23 mode, and Clang/libc++ supports it experimentally. CMake+ builds the std module BMI **once per toolchain and flag set, cached machine-wide**, so users get it without setup. It requires the module-capable graph (Doc 5 §5.3) but *not* full user-module support, so it can ship before general module support. It requires source changes (`import std;`), so it is opt-in.

### L8: Lean hot path (native executor)

For no-op and all-hit builds, the remaining overhead is process spawning (one cache-wrapper process per action under Ninja) and file copying.
- **Gate G1 is moved from M4 to M3.** If wrapper overhead exceeds 10% of all-hit build time, the native executor (in-process cache lookups, no wrapper process) is built in M4.
- ReFS (Dev Drive) block cloning makes cache restores almost free [Hypothesis].
- `cmakeplus doctor` tells users when Defender, path depth or a network drive is slowing them down, and how to fix it (Dev Drive + performance mode: Microsoft claims up to 30% on builds, a vendor figure ([Windows blog](https://blogs.windows.com/windowsdeveloper/2023/06/01/dev-drive-performance-security-and-control-for-developers/))).

## 18.3 What will *not* make CMake+ faster (and is not planned)

| Idea | Why not |
|---|---|
| A faster scheduler or graph loader than Ninja | Ninja's overhead is already < 5% of the build at this size (Doc 1 §1.2). Even a 2× faster scheduler saves milliseconds. |
| A daemon / file watcher | Saves ≤ 100 ms per build at this size, at a high staleness risk on Windows (Doc 2, assumption 3) |
| `/MP` multi-file compiles | Breaks per-file caching and accounting. Action-level parallelism already saturates the cores. |
| Weakening the cache key for higher hit rates | A wrong binary is worse than a slow one (Ground Rule 5) |
| Skipping header-dependency checks | Same |

## 18.4 "Fast by default" settings

These are the defaults `cmakeplus init` writes. Imported projects get the safe subset (no unity, no stdlib PCH) until the checks pass.

| Setting | Debug | Release | Why it is fast |
|---|---|---|---|
| Debug info | `/Z7` | `/Z7` | Cacheable (Doc 7 §7.9) |
| Determinism | `/Brepro` | strict | Early cutoff, cache sharing |
| Local cache | on | on | Branch switches and rebuilds become restores |
| Team cache | read (if configured) | read (if configured) | L2 |
| Linker | lld-link if the probe passes, else link.exe `/INCREMENTAL` | link.exe `/OPT:REF,ICF` (or lld-link if chosen) | L3 |
| Import-lib cutoff | on | on | L3 |
| Unity | adaptive (new projects) | adaptive (new projects) | L5 |
| PCH | suggested | suggested | L6 |
| vcpkg binary cache | local + team (if configured) | same | L9 |
| Parallelism | logical cores, `link` pool = cores/4; by memory on Linux (vendored Ninja patch 10) | same | L10 |

## 18.5 Speed goals (targets to validate, not promises)

Two baselines are used (Doc 13 adds **B-CD**, "default CMake": the VS or Ninja generator with CMake's default flags and no cache, PCH or unity, i.e. what most projects use) alongside B-CN, the tuned CMake + Ninja baseline.

| Goal | vs default CMake (B-CD) | vs tuned CMake (B-CN / B-CNS) | Tag |
|---|---|---|---|
| Configure, warm (scenario 10b) | ≥ 25× faster | ≥ 25× faster | [Hypothesis] |
| Re-configure after adding a source (10c) | ≥ 20× faster | ≥ 20× faster | [Hypothesis] |
| Clean build, no cache, new project with fast defaults (1) | ≥ 2× faster (unity + PCH + lld) | ≤ 1.0× (parity when B-CN also uses unity and PCH) | [Hypothesis] |
| Clean build, team cache warm (9b) | ≥ 5× faster | ≥ 1.3× faster (link caching) | [Hypothesis] |
| Single `.cpp` edit in a multi-DLL project (3) | ≥ 2× faster (lld + import-lib cutoff) | ≥ 1.3× faster (import-lib cutoff) | [Hypothesis] |
| Comment-only header edit (4a variant) | ≥ 3× faster (early cutoff: compiles, no links) | ≥ 1.5× faster | [Hypothesis] |
| No-op (2) | ≥ 2× faster than MSBuild; parity with Ninja | parity (≤ 1.25×) | [Hypothesis] |

If the benchmarks disprove a goal, the result is published along with the profiler breakdown. "Faster" must stay a measured claim.

## 18.6 Correctness guardrails for the speed features

| Feature | What can go wrong | Guardrail |
|---|---|---|
| Unity | `static` and anonymous-namespace name collisions; `#define` leaking between files; `using namespace` leaking | `cmakeplus check --unity` builds every chunk and every member separately once, and reports differences. Opt-out per file (`unity_exclude`). Off for imported projects until the check passes. |
| Adaptive isolation | Different TU composition between developers | The isolation set is part of the unity files' content, so cache keys separate them. The oracle compares like with like. |
| PCH / stdlib PCH | Changed meaning when macros precede includes | Suggest-only by default; a lint for the stdlib PCH; opt-in |
| lld-link | Incompatibilities (some `.lib` features, `/LTCG` objects from MSVC) | A capability probe per project; automatic fallback to link.exe with a note |
| Early cutoff | Relies on deterministic output | It is only an optimization: a non-deterministic compiler just means no cutoff, never a wrong build |
| Team cache | Poisoning | Doc 7 trust model: CI-only writes, verification, sampling verifier |

## 18.7 Effect on the roadmap and effort

| Change | Milestone | Added effort |
|---|---|---|
| lld-link probe + default, import-lib cutoff, early cutoff wrapper | M3 | +50 h |
| Adaptive unity + `check --unity` | M3 | +70 h |
| PCH suggestion + `pch --apply` + `report --pch` | M3 | +40 h |
| sccache shared backend auto-config | M3 | +10 h |
| Gate G1 moved to M3 (the decision only; building happens in M4 if it passes) | M3 | +0 h |
| Stdlib PCH (opt-in) | M5 | +40 h |
| `import std` support | post-M5 (before 1.0 if time allows) | +80 h |

The total rises from about 1,700 h to about **1,900 h** for the base case, plus 80 h if `import std` makes 1.0. Doc 12 is updated accordingly.
