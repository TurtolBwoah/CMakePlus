# The original plan

> This plan was written in December 2026, before most of the code. It explains why Windhover is built the way it is. Notes in it say
> where something was built differently. Later decisions are in [`docs/design`](../design/), and how to use Windhover is in the [guide](../guide/index.md). A comment in the code such as
> "Doc 7 §7.5" means section 7.5 of document 7 here.
>
> Windhover was called CMake+ and then Kestrel at the time, so read `kestrel` as `wind` and `kestrel.toml` as `windhover.toml`.

This folder is a critical technical assessment and implementation plan for the build system that was proposed as "Kestrel". It contains no implementation code: only configuration examples, data-structure sketches and interface declarations.

> **Name.** The product is named **Kestrel**, after the small falcon; until December 2026 it was called CMake+. The CLI is `kestrel`, and the manifest is a fixed file name, **`kestrel.toml`**. There is no `.cpm` extension, to avoid colliding with CPM.cmake. The new name removes the trademark risk that the old one had (Doc 2, assumption 8; Doc 14, R4).

## Table of contents

| # | Document | Depth |
|---|---|---|
| 1 | [Executive assessment](01-executive-assessment.md) | Deep |
| 2 | [Competitive landscape and challenged assumptions](02-landscape-and-assumptions.md) | Standard |
| 3 | [Technical architecture](03-architecture.md) | Standard |
| 4 | [Module specifications](04-module-specifications.md) | Tiered A/B/C |
| 5 | [Build graph and scheduler design](05-build-graph-and-scheduler.md) | Deep |
| 6 | [Incremental compilation design](06-incremental-compilation.md) | Deep |
| 7 | [Build caching design and shareability matrix](07-build-caching.md) | Deep |
| 8 | [Compiler and linker integration](08-compiler-linker-integration.md) | Standard |
| 9 | [vcpkg integration design](09-vcpkg-integration.md) | Deep |
| 10 | [Configuration format specification](10-configuration-format.md) | Standard |
| 11 | [Repository structure](11-repository-structure.md) | Standard |
| 12 | [Development roadmap](12-roadmap.md) | Standard |
| 13 | [Benchmarking methodology](13-benchmarking.md) | Standard |
| 14 | [Risk register](14-risk-register.md) | Standard |
| 15 | [Hardest problems and de-risking spikes](15-hardest-problems.md) | Deep |
| 16 | [First-milestone implementation checklist](16-first-milestone-checklist.md) | Standard |
| 17 | [Open questions for the project owner](17-open-questions.md) | Standard |
| 18 | [Speed strategy: how Kestrel gets a lot faster than CMake](18-speed-strategy.md) | Deep (addendum, added after the owner set the speed goal) |
| 19 | [Performance plan: flame graphs of Kestrel, CMake and Meson, and what to build next](19-performance-plan.md) | Measured (2026-12-14) |

## Assumptions (the Context fields were left blank)

| Field | Assumed value | Where it changes the plan |
|---|---|---|
| Team | **1 developer, part-time (~15 h/week ≈ 650 h/year)** | Roadmap effort (Doc 12) and scope cut (Doc 1 §6). A 3-FTE alternative is costed alongside the base case. |
| v1.0 date | **About 29–33 months after start under the base case** (about 1,900 h including 30% contingency and the Doc 18 speed work), about 10–12 months with 3 FTE and extended scope | Doc 12 |
| Primary users | **The owner's own projects first, then small Windows/MSVC game and app teams** | Determines which compatibility work is worth doing (Doc 9, Doc 10 migration) |
| Project size | **50–500 TUs, 5–30 vcpkg dependencies** | Doc 1 time breakdown; this size is why daemon and native-engine work does not pay off |
| Hard constraints | **Coexists with Visual Studio; no admin rights; vcpkg stays; Windows x64 first** | Doc 8 (no admin rules out Defender exclusions and Dev Drive creation by the tool) |

## How claims are tagged

- **[Measured/Cited]**: from a source, which is linked.
- **[Estimated]**: the reasoning is shown inline.
- **[Hypothesis]**: must be validated by a benchmark in Doc 13 before anyone relies on it.

## Primary sources consulted (verified during this assessment)

- Ninja manual (pools, `restat`, `dyndep` since 1.10): https://ninja-build.org/manual.html
- Ninja dyndep PR (C++20 modules / Fortran): https://github.com/ninja-build/ninja/pull/1521
- Evan Martin, "Ninja" in *The Performance of Open Source Software*: https://aosabook.org/en/posa/ninja.html
- Evan Martin, "The Success and Failure of Ninja" (2020): https://neugierig.org/software/blog/2020/05/ninja.html
- MSVC `/scanDependencies` (P1689R5, VS 2022 17.2+): https://learn.microsoft.com/cpp/build/reference/scandependencies
- MSVC `/sourceDependencies` (VS 2019 16.7+): https://learn.microsoft.com/cpp/build/reference/sourcedependencies
- MSVC `/Z7`, `/Zi`, `/ZI`: https://learn.microsoft.com/cpp/build/reference/z7-zi-zi-debug-information-format
- vcpkg binary caching reference: https://learn.microsoft.com/vcpkg/reference/binarycaching
- vcpkg triplet variables (`VCPKG_BUILD_TYPE`, `VCPKG_HASH_ADDITIONAL_FILES`): https://learn.microsoft.com/vcpkg/users/triplets
- vcpkg environment variables (`VCPKG_MAX_CONCURRENCY`, default logical cores + 1): https://learn.microsoft.com/vcpkg/users/config-environment
- vcpkg usage files (plain text, human-oriented): https://learn.microsoft.com/vcpkg/maintainers/handling-usage-files
- vcpkg Feb 2025 release (`x64-windows-release` became a tested triplet): https://devblogs.microsoft.com/cppblog/whats-new-in-vcpkg-february-2025-package-installation-performance-new-tested-triplet-and-more/
- CMake 4.3 release notes (CPS import/export no longer experimental): https://cmake.org/cmake/help/v4.3/release/4.3.html
- Kitware, "Common Package Specification is Out the Gate": https://www.kitware.com/common-package-specification-is-out-the-gate/
- sccache README (MSVC `/Zi` needs a unique `/Fd` per object, or `/Z7`): https://docs.rs/crate/sccache/0.14.0/source/README.md
- Mozilla bug 1318370 (shared PDB not cacheable): https://bugzilla.mozilla.org/show_bug.cgi?id=1318370
- Defender performance mode on Dev Drive: https://learn.microsoft.com/defender-endpoint/microsoft-defender-endpoint-antivirus-performance-mode
- Dev Drive announcement ("up to 30%" build time, vendor benchmark): https://blogs.windows.com/windowsdeveloper/2023/06/01/dev-drive-performance-security-and-control-for-developers/
- Buck2 DICE: https://buck2.build/docs/insights_and_knowledge/modern_dice/
- Bazel issue on MSVC `/experimental:deterministic`: https://github.com/bazelbuild/bazel/issues/9466
- LLVM blog, deterministic builds with clang and lld: https://blog.llvm.org/2019/11/deterministic-builds-with-clang-and-lld.html

## Claims that still need verification

These are stated from general expertise and were **not** verified against a primary source in this pass. Verify each one before it drives a decision.

1. Absolute Ninja no-op timings on Windows for 1k–50k edges. Only Chromium-era secondary reports were found: "under a second" against make's "10 seconds" ([LWN](https://lwn.net/SubscriberLink/706404/16c7573f7b6bd7e3/)). Spike S1 in Doc 15 measures them.
2. `CreateProcess` cost on Windows 11 with Defender real-time protection on vs. off, per compiler launch. Doc 1 uses an estimate.
3. Whether `/Brepro` and `/pathmap:` are still undocumented-but-working in MSVC 19.4x, and whether `/experimental:deterministic` still implies `/Brepro`. Only Bazel issue threads were found.
4. `cmake --find-package` mode status. Expected: discouraged and kept only for compatibility. Not relied on.
5. The exact list of inputs to vcpkg's ABI hash. Microsoft documents the concept and the `VCPKG_HASH_ADDITIONAL_FILES` and `VCPKG_DISABLE_COMPILER_TRACKING` controls. The full input list was found only in a third-party summary. Read `vcpkg x-set-installed` / `--debug` output for the authoritative list (spike S4).
6. Current per-compiler C++23 library status (`std::print`, `import std`, `std::generator`, `std::flat_map`) for MSVC 19.44+, GCC 15 and Clang 20/21. Check the cppreference compiler-support table at implementation time.
7. How many vcpkg ports ship CPS (`.cps`) files today. Expected: very few, because CPS export only became stable in CMake 4.3.
8. lld-link's speed relative to link.exe on PDB-heavy Debug links. Commonly reported as large but workload-dependent. Benchmark it (Doc 13, scenario L).
9. FASTBuild's current cache key semantics for MSVC (it preprocesses and hashes). Read the FASTBuild docs and source before positioning against it.

## Coverage of this pass

All 17 documents are present. No document was cut to a stub. The depth emphasis requested for Docs 1, 5, 6, 7, 9 and 15 was applied.
