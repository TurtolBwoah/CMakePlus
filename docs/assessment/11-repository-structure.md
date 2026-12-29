# 11. Repository Structure and Engineering Standards

## 11.1 Layout

```
wind/
├── CMakeLists.txt              # bootstrap build (M0–M2); kept as a fallback after self-hosting
├── windhover.toml                  # self-hosting build (from M3)
├── bootstrap/
│   └── bootstrap.ps1, bootstrap.py   # single-invocation unity compile of wind (no CMake, no Ninja)
├── src/
│   ├── diag/                   # L0
│   │   ├── include/windhover/diag/*.hpp   # module interface (the only includable headers)
│   │   └── *.cpp, detail/*.hpp        # implementation (private)
│   ├── platform/               # L1
│   │   ├── include/windhover/platform/*.hpp
│   │   ├── win32/*.cpp         # compiled only on Windows
│   │   └── posix/*.cpp         # compiled only on Linux/macOS
│   ├── fp/                     # L2  hashing, paths, stat cache
│   ├── manifest/               # L3
│   ├── toolchain/              # L3  abstraction + discovery
│   │   ├── include/windhover/toolchain/*.hpp
│   │   ├── msvc/  clang/  gcc/ # backends
│   ├── pkg/                    # L4  provider interface, CPS/probe/pkg-config readers
│   │   └── vcpkg/              # L7  (depends on sched)
│   ├── model/                  # L4
│   ├── graph/                  # L5
│   ├── state/                  # L6
│   ├── cache/                  # L6
│   │   └── reapi/
│   ├── sched/                  # L6
│   ├── exec/                   # L7  ninja/ and native/ executors, process groups
│   ├── export/  testrun/  profile/    # L8
│   └── cli/                    # L9  main.cpp
├── third_party/                # vendored, pinned, each with LICENSE + VERSION.txt + update script
│   ├── tomlplusplus/  blake3/  xxhash/  zstd/  (fmt/)  catch2/
│   └── ninja/                  # source, built as a separate exe and shipped alongside wind
├── data/
│   └── port-hints.toml         # vcpkg port → CMake package/targets (Doc 9 §9.6)
├── schemas/
│   └── windhover-1.schema.json
├── tests/
│   ├── unit/<module>/          # Catch2, one test exe per module
│   ├── integration/            # end-to-end projects + golden outputs
│   ├── oracle/                 # rebuild oracle corpus + mutation driver (Doc 6 §6.8)
│   ├── fuzz/<target>/          # libFuzzer harnesses + seed corpora
│   ├── corpus/ports/           # top-50 vcpkg port resolution test (Doc 9)
│   └── manifest/format-1/      # conformance: valid/invalid manifests + expected diagnostics
├── bench/
│   ├── harness/                # scenario runner (Doc 13)
│   ├── projects/               # pinned submodules / fetch scripts + their windhover.toml ports
│   └── results/                # committed JSON results per release (hardware-tagged)
├── docs/
│   ├── assessment/             # this document set
│   ├── design/                 # living design docs (ADRs: docs/design/adr-NNN-*.md)
│   └── user/                   # user guide, manifest reference (generated from schema)
├── examples/                   # the three examples of Doc 10 + more; built in CI
├── tools/
│   ├── check_layering.py       # module dependency rule checker
│   └── ...                     # release, vendoring scripts
└── .github/workflows/          # CI (Windows first)
```

**Why "public headers" live per module:** Windhover is an application, not a library, so there is no external public API in v1. The module interface headers (`src/<m>/include/windhover/<m>/`) are the "public headers" *between modules*, and only they may be included across module boundaries. `detail/` headers are private. A stable library API (for IDE plugins) is a post-1.0 question.

## 11.2 Build of Windhover itself and bootstrapping

| Stage | How Windhover is built | Milestone |
|---|---|---|
| B0 | CMake + Ninja (`CMakeLists.txt`) with vcpkg-free vendored deps | M0–M2 |
| B1 | `bootstrap.ps1`: one `cl.exe` invocation per module over unity `.cpp` files, producing `windhover.exe` without CMake or Ninja (as Ninja's own `configure.py --bootstrap` does). Needs only a VS developer prompt. | From M1, maintained |
| B2 | **Self-hosting:** the B1 or B0 binary builds Windhover from `windhover.toml`. CI builds both ways and requires the resulting test suites to pass. Under deterministic flags, the outputs of a Windhover-built Windhover (stage 2) and a stage-2-built Windhover (stage 3) must be bitwise identical. | **M3 (v0.2) milestone** |

Third-party dependencies are **vendored, not pulled through vcpkg**, so Windhover can bootstrap on a machine with nothing but MSVC. vcpkg is used only by Windhover *as a tool*, never to build Windhover.

## 11.3 Module dependency rules and enforcement

The rules are the layer table in Doc 3 §3.3. They are enforced in two independent ways:

1. **Build-level enforcement.** Each module is its own static library target. Its include path contains only its own `include/` and those of its allowed dependencies, so an illegal `#include <windhover/exec/...>` from `graph` fails to compile. This works identically in CMake (B0) and `windhover.toml` (B2): `public_deps` match the allowed edges.
2. **CI check `tools/check_layering.py`.** It parses every `#include <wind/<m>/...>`, compares it against `tools/layers.toml` (the single source of truth), and fails with the offending file and line. It also rejects:
   - any include of another module's `detail/` header,
   - any `win32/` or `posix/` header outside `platform` (and outside the toolchain backend that legitimately needs Windows APIs: `toolchain/msvc` may include `<windows.h>` through `platform` wrappers only),
   - global mutable state: a clang-tidy check plus a grep for namespace-scope non-const variables outside an allowlist (`diag` logger sink, `platform` console).

## 11.4 CI

| Job | Platform | Trigger | Content |
|---|---|---|---|
| build-test | windows-2022 (VS 2022 latest), windows with the newest VS release | every PR | B0 build, unit + integration tests, layering check, clang-tidy (subset) |
| oracle-fast | windows | every PR | Deterministic oracle sequences (≈ 10 min) |
| bootstrap | windows | every PR | B1 bootstrap + smoke |
| linux | ubuntu (GCC 14, Clang 19+) | every PR from M4 | build + tests |
| fuzz | linux clang + windows clang-cl | nightly | 10 min per fuzz target; corpus minimized and committed weekly |
| oracle-random | windows | nightly | Randomized sequences, 2 h |
| ports-corpus | windows | nightly + on `data/port-hints.toml` change | Top-50 vcpkg port resolution (Doc 9) |
| bench | dedicated self-hosted machine (fixed hardware) | weekly + release | Doc 13 scenarios; regressions > 5% flagged |
| self-host | windows | every PR from M3 | B2 stage-2/stage-3 comparison |

## 11.5 Engineering standards

### Language and library: C++23 subset (decided)

Targets: **MSVC 19.40+ (VS 2022 17.10+), GCC 14+, Clang 19+ (libc++ 19+ or libstdc++ 14+).** Verify each row against the cppreference compiler-support table at implementation time (Doc 0, item 6).

| Feature | MSVC 19.40+ | GCC 14 | Clang 19 / libc++ | Policy |
|---|---|---|---|---|
| `std::expected` | Yes | Yes | Yes | **Use** (error handling) |
| `std::format` | Yes | Yes | Yes | **Use** |
| `std::print` / `println` | Yes | Yes | Yes (libc++ 18+) | Allowed. Output goes through `diag`, which writes UTF-8 bytes via `WriteFile`/`WriteConsoleW` because of Windows console encoding. Do not rely on `std::print`'s console behavior. |
| Deducing `this` | Yes | Yes | Yes (Clang 18+) | Allowed, sparingly |
| `std::ranges` (C++20) + `std::ranges::to` (C++23) | Yes | Yes | Yes (libc++ 17+) | Use. Avoid view pipelines in hot loops (debug performance on MSVC). |
| `std::flat_map` / `flat_set` | Recent MSVC STL only [verify] | GCC 15 | libc++ 20 | **Do not use.** Use a sorted vector + small helpers. |
| `std::generator` | Yes [verify version] | GCC 14 | **No** in libc++ 19 | **Do not use** |
| `std::mdspan` | Yes | No (GCC 14) | libc++ 17+ | Not needed |
| `import std;` / named modules in Windhover's own code | Works with MSVC; experimental elsewhere | Experimental | Experimental | **Do not use for Windhover itself** until our own modules support ships. clangd/IntelliSense friction, and bootstrap simplicity. |
| `std::stacktrace` | Yes | Requires `-lstdc++exp` | No | Optional, behind a wrapper, for crash reports |
| `std::jthread` / `stop_token` | Yes | Yes | Yes (libc++ 18+) | **Use** for cancellation |
| `std::move_only_function` | Yes | Yes | No in libc++ 19 [verify] | Use a local implementation or `std::function` |
| `constexpr` `std::bitset`/`unique_ptr` etc. | — | — | — | Not relied on |
| `#embed` (C23/C++26) | No | GCC 15 (C) | Clang 19 | Do not use |

### Error handling (decided)

- **`std::expected<T, diag::Error>` for every failure that can be expected:** bad manifest, missing file, failed process, cache miss/corruption, vcpkg failure. These form the vast majority, and they flow into diagnostics.
- **Exceptions only for programming errors and resource exhaustion:** `std::bad_alloc`, contract violations in debug builds (via an `WINDHOVER_ASSERT` that throws `InternalError` in tests and calls `std::abort` with a crash report in release). One top-level `catch` in `main` turns them into a crash report (`%LOCALAPPDATA%\windhover\crash\*.txt` with version, command line and stack trace if available).
- Rationale: build-tool failures are data, not exceptional control flow. The expected path must be cheap on Windows, where table-based unwinding costs are significant on throw. Third-party code that throws (toml++ in its default mode) is wrapped at the boundary. toml++ is built with `TOML_EXCEPTIONS=0`, which returns `parse_result`.
- `[[nodiscard]]` on every `Result`-returning function; `-Werror=unused-result` equivalent (`/we4834` on MSVC).

### Ownership, types and state

- RAII wrappers for every OS handle (`UniqueHandle`, `MappedFile`, `JobObject`). No raw `CloseHandle` outside `platform`.
- Strong ID types (`ActionId`, `ArtifactId`, `PathId`); no implicit conversions; `enum class` everywhere.
- **No global mutable state** except the log sink. Context objects (`BuildContext`) are passed explicitly.
- Hot data in struct-of-arrays with dense ids. Strings interned. Paths stored once.
- Concurrency: single-owner scheduler thread plus message passing. Shared data is immutable after freeze (`Graph`). Data that must be mutable and shared (`StatCache`) is sharded with mutexes. No lock-free code without a benchmark proving the need.

### Third-party dependency policy

1. Vendored, pinned, license-compatible (MIT, BSD, Apache-2.0, BSL, Zlib, CC0). **No copyleft** in the shipped binary.
2. Each dependency needs a written reason (an ADR) and a removal plan.
3. Header-only or single-TU preferred. Compiled in unity mode in bootstrap B1.
4. Total vendored code: < 150k lines excluding tests.

| Purpose | Choice | Alternative | Reason |
|---|---|---|---|
| TOML | **toml++** (MIT) | toml11 | Source positions for diagnostics; speed; no-exceptions mode |
| Hashing (content) | **BLAKE3** (CC0/Apache-2.0, C impl) | SHA-256 | Speed, SIMD; cryptographic strength for the remote cache |
| Hashing (tables) | **xxHash xxh3** (BSD-2) | — | Speed |
| Compression | **zstd** (BSD) | lz4 | Ratio/speed balance for the cache |
| Formatting | `std::format`; **{fmt}** only if a needed feature is missing | — | Fewer dependencies |
| JSON (CPS, P1689, `/sourceDependencies`, File API) | **simdjson** (Apache-2.0) for reading or **nlohmann/json** (MIT) | glaze | simdjson's on-demand parsing is fast for `/sourceDependencies` files read in hot paths. nlohmann is simpler for rarely read files. Decide in spike S1 by parse cost per compile. |
| Testing | **Catch2 v3** (BSL-1.0) | doctest, GoogleTest | Generators + benchmarks |
| Property tests | Catch2 generators + local shrinking; **RapidCheck** if insufficient | — | |
| Fuzzing | libFuzzer | AFL++ | Works with clang-cl on Windows |
| CLI parsing | Hand-written table, or **CLI11** (BSD-3) | — | |
| Ninja | Vendored source, built as `ninja.exe` (Apache-2.0) | system Ninja | Version pinning (dyndep, behaviors) |

### Fuzzing targets (required)

The manifest parser + evaluator, the `cfg` expression parser, the Makefile depfile parser, the `/sourceDependencies` JSON reader, the `/showIncludes` filter, the P1689 reader, the CPS reader, the pkg-config parser, File API reader, `graph::deserialize`, build-log replay (with truncation and bit flips) and the COFF `.drectve` reader. Every crash or hang is a P1 bug. The corpus is checked in.

### Property-based tests for the graph engine (required)

- Random DAGs (1–5k nodes, random fan-in and fan-out, random pools and resource needs) → schedule with a fake clock. Properties: every node runs exactly once; no node starts before its deps; resource budgets are never exceeded; total makespan ≤ the critical-path lower bound × (1 + slack) for unlimited resources; cancellation at a random time leaves no `Running` tasks and no log records for unfinished tasks.
- Random graph + random dyndep fragments: either a cycle error, or the schedule respects the added edges.
- Serialize → deserialize → equal (including `contentHash`).
- Random usage-requirement graphs: propagation is order-deterministic and idempotent.

### The rebuild-oracle correctness suite (required)

Doc 6 §6.8. It is a merge gate from M2 on.

### Logging and documentation

- `diag` levels: error, warning, note, info (default prints only progress), verbose (`-v`: commands), debug (`--log=debug:graph,state`), trace (`--log=trace:*`, JSON lines to a file).
- Every rebuild decision is loggable with its reason (`wind build --explain`, the same engine as `wind explain`).
- ADRs (`docs/design/adr-*.md`) for every decision tagged D# in Doc 1 and every rejected alternative. The user documentation's manifest reference is generated from the JSON Schema plus the conformance examples.
