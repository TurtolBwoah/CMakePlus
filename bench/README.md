# Benchmarks (Doc 13)

`bench/harness/bench.py` times Windhover against CMake + Ninja on the same
project, using the scenarios in `harness/scenarios.toml` (Doc 13 §13.3).

```sh
# Use a Release build of windhover: a Debug build is several times slower on
# the no-op path. Both tools use the ninja that sits next to windhover.
python3 bench/harness/bench.py --wind build/bin/wind --work /tmp/bench
python3 bench/harness/bench.py --wind build/bin/wind --work /tmp/bench \
    --size 20,50,10 --empty           # 1,001 near-empty TUs: tool overhead only
python3 bench/harness/bench.py ... --sccache    # adds F-S and B-CNS (sccache on PATH)
python3 bench/harness/bench.py ... --meson      # adds B-MN: Meson + Ninja (meson on PATH)
python3 bench/harness/bench.py ... --project path/to/project   # needs windhover.toml + CMakeLists.txt
```

- **Tools:** F-N (`wind build`) and B-CN (`cmake -G Ninja` with matched
  flags, then `ninja -C`). With `--sccache`, also F-S and B-CNS. With
  `--meson`, also B-MN (`meson setup --buildtype=debug`, `warning_level=0`,
  then `ninja -C`; the synthetic project writes a matching `meson.build`).
- **Project:** `harness/gen_synthetic.py` writes N static libraries × M TUs × K
  headers plus an executable, as both `windhover.toml` and `CMakeLists.txt`.
  Every TU includes `common/common.h` (scenario 4a). One TU per library
  includes its last header (4b).
- **Protocol:** each scenario runs `reps` times with the tools interleaved.
  Incremental scenarios start from an untimed warm build. The JSON output has
  every sample plus median, min, max and IQR, and the machine and tool versions.
- **Times:** wall clock of the whole command. CMake clean builds include
  configure, which is also reported on its own as `configure_s`. The CMake
  build step runs `ninja -C` directly, the fastest way to drive a CMake tree.

## First results (0.0.1, Linux container)

These were measured on a shared 4-core Linux VM with GCC 13, CMake 3.28,
ninja 1.12.1 for both tools, and the Debug config. They are not the Doc 13
reference machine, and the Windows/MSVC numbers that the goals are about are
still missing. Medians are in seconds. The raw data is in `results/0.0.1/`.

| Scenario | 201 TUs, light code: F-N | B-CN | ratio | 1,001 empty TUs: F-N | B-CN | ratio |
|---|---|---|---|---|---|---|
| 1 clean | 18.40 | 18.86 | 0.98 | 5.39 | 5.41 | 1.00 |
| 2 no-op | 0.008 | 0.016 | 0.54 | 0.022 | 0.031 | 0.73 |
| 3a comment in a leaf source | 0.394 | 0.503 | 0.78 | 0.087 | 0.154 | 0.56 |
| 3b code in a leaf source | 0.503 | 0.504 | 1.00 | 0.145 | 0.150 | 0.97 |
| 3c code in the first library | 0.520 | 0.498 | 1.04 | 0.154 | 0.143 | 1.07 |
| 4a comment in a header every TU includes | 18.00 | 18.31 | 0.98 | 5.05 | 4.88 | 1.03 |
| 4b code in a header one TU includes | 0.405 | 0.508 | 0.80 | 0.022 | 0.034 | 0.66 |
| 6 clean, -j1 / -j2 / -j4 | | | | 20.95 / 9.85 / 5.12 | 19.65 / 9.61 / 4.67 | 1.07 / 1.03 / 1.10 |

What this shows so far:

- **No-op (G-noop):** Windhover is faster than `ninja -C` on the CMake tree, which
  re-checks its `CONFIGURE_DEPENDS` globs on every build. Getting there meant
  two fixes found by this harness: the pre-pass now loads `.ninja_deps` only
  when a recorded input changed, and signatures are not rewritten when nothing
  ran (97 ms → 11 ms on the small project).
- **Early cutoff (L4)** shows in 3a and 4b. A comment, or an unused inline
  function, leaves the objects unchanged, so Windhover skips the archive and the
  link while CMake relinks.
- **Wrapper cost (gate G1 input):** with empty TUs, the `__preserve-mtime`
  wrapper adds about 1.3 ms per compile at -j1 (+7%, up to +10% at -j4). With
  real code it disappears in the noise (scenarios 1 and 4a, light code). Doc 12
  G1 asks for more than 10% of an all-hit clean build *after* our own cache;
  this run is not that measurement, but it bounds the spawn cost.
- **Not measured yet:** Windows/MSVC (the platform the goals are about), sccache
  scenarios (9), configure with vcpkg (10), the large projects of Doc 13 §13.6,
  peak memory and I/O.

## The cache with large precompiled headers and several checkouts (27 December 2026)

Linux container with 4 cores, own cache on, seconds, one to three runs each. rocksdb 8.9.1 and protobuf
3.21.12 with `std_pch` and `project_pch`, imported from their CMake files.

| Case | Before | Now |
|---|---|---|
| rocksdb, GCC 13, debug, everything cached, ext4 | 1.80 to 1.96 | 1.04 to 1.35 |
| the same on XFS, where files share content with the cache | 1.68 (with the first change only) | 0.88 to 0.90 |
| rocksdb, switch to a branch where a header that everything uses differs, and back | 3.4 | 1.43 to 1.47 |
| protobuf, Windhover Clang, release, unused function added to `message.h`, from the second edit on | 15.9 to 16.9 | 6.85 to 6.99 |
| the same, first edit | 15.9 to 16.9 | 17.3 |
| protobuf, debug, a second checkout at another path (`portable`), GCC 13 | 20.9 | 0.49 |
| the same with Clang 18 | 16.5 | 0.44 |

One build split over four machines with `--shard` (seconds, one run each, without the time that a CI service takes to start
machines and to move caches between jobs):

| | one machine | slowest of four parts | last job, everything from the cache |
|---|---|---|---|
| protobuf, debug, GCC 13, container, 4 cores | 25.2 | 10.5 | 0.64 |
| rocksdb, debug, GCC 14, GitHub's ubuntu-24.04 | 166 | 69 and 108 (two runs) | 7 |
| rocksdb, debug, MSVC, GitHub's windows-2022 | 214 | 65 and 70 (two runs) | 41 |

With MSVC the last job found 593 of 694 results. The likely reason (not traced) is that each part makes its own precompiled standard header, no two of which are
equal, and what was compiled with another part's header does not count. rocksdb's own program did not link there (the
imported manifest names a library of CMake's build), so its last job is short of that link.

The first build after pulling a change to a header that every file reads, protobuf in debug, with and without
`wind warm` in the night before (seconds, 4 cores, one run each):

| Compiler | without | with | the work in the night |
|---|---|---|---|
| GCC 13 | 29.2 | 0.43 | 26.6 |
| Clang 18 | 17.3 | 0.18 | 15.8 |

The same with MSVC, whose results fit other folders since 29 December 2026. GitHub's windows-2022 (4 cores, MSVC 19.44), debug,
seconds, one run each:

| Case | rocksdb 8.9.1 | protobuf 3.21.12 |
|---|---|---|
| everything compiled | 70.4 | 19.6 |
| a second checkout at another path (`portable`) | 8.4 | 2.9 |
| the first edited source there, which also makes that folder's precompiled header | 11.7 | 3.0 |
| after pulling a header edit | 70.9 | 18.0 |
| the same after `wind warm` | 8.1 | 2.4 |
| the work in the night | 72.6 | 19.4 |

What is left is the linking, which every folder does for itself (rocksdb: two programs).

A second computer over SSH (`--with`): two network namespaces of one machine, 2 cores each, protobuf in debug,
nothing cached here, one run each. The link between them is faster than a real network; 14 MB went over it with Clang, 111 MB
with GCC (69 MB of it precompiled headers, once).

| Compiler | 2 cores alone | with 2 cores of a second computer | when that one built the project before |
|---|---|---|---|
| GCC 13 | 47.8 | 30.3 | not measured |
| Clang 18 | 27.9 | 15.9 | 3.1 (through a pipe instead of SSH) |

With MSVC, through Windows' own SSH server on GitHub's windows-2022, 2 of its 4 cores each (29 December 2026, one run each):

| Compiler | 2 cores alone | second computer, first time ever | second time | third time |
|---|---|---|---|---|
| MSVC 19.44 | 35.6 | 37.6 | 21.0 | 14.1 |

The first time gains nothing here: Windhover and 2,297 files are copied first, which took 17 s. In the third build 95 files came from the
other computer's cache.

Tried and left out: a build folder and cache in memory (2 to 9% faster, Linux only) and placing long compiles on
fast cores (at most 0.6%, simulated from recorded builds).

## Builds from the cache (December 2026)

Clean build folder, everything cached. Linux container with 4 cores, GCC 13, Debug, median of
3 builds in seconds. Windhover uses its own cache with the sampling check off
(`WINDHOVER_CACHE_VERIFY=0`); ccache 4.9.1 and sccache 0.16.0 run under `ninja` on the CMake
tree, without the time CMake needs to configure.

| Project | Windhover before | Windhover now | ccache | sccache |
|---|---|---|---|---|
| 201 TUs, light code | 0.36-0.41 | 0.08 | 0.56 | 0.69 |
| 1,001 empty TUs | 1.09-1.13 | 0.12 | 1.00 | 1.27 |

The same 201 TUs with an empty local cache, from bazel-remote 2.6.1 behind a proxy that adds a
delay:

| Round trip | Windhover before | Windhover now |
|---|---|---|
| 2 ms | 1.15 | 0.30 |
| 20 ms | 3.91 | 0.56 |

GitHub's `windows-2022` runner, Debug, everything cached locally:

| Project | Compiler | Windhover before | Windhover now |
|---|---|---|---|
| 201 TUs, light code | MSVC | 0.73 | 0.24 |
| 201 TUs, light code | clang-cl | 1.18 | 0.18 |
| 601 empty TUs | MSVC | 1.18 | 0.28 |
| 601 empty TUs | clang-cl | 1.23 | 0.27 |

Precompiled headers from the cache: Windhover's own code (`std_pch`), same runner, clean build
folder, filled cache, median of 3. Before, the header was built again and everything that uses it
compiled again. "Now" still compiles the five files that mention `__DATE__` or `__TIME__` in their text.

| Build | Compiler | Before | Now |
|---|---|---|---|
| Debug | MSVC | 64.6 | 8.8 |
| Debug | clang-cl | 45.4 | 7.8 |
| Release | MSVC | 209.0 | 19.8 |
| Release | clang-cl | 101.8 | 9.0 |

By default Windhover compiles 1% of local and 5% of remote hits again to check them. That is on top
of these times.

## Meson comparison (0.0.1, same container)

Meson 1.12.1 + the same ninja, GCC 13, Debug. Medians in seconds; the raw
data is in `results/0.0.1-meson/`. The clean-build row for 201 TUs is from the
first run (3 repetitions), before the fixes below; the other rows are after.

| Scenario | 201 TUs: F-N | B-MN | B-CN | 1,001 empty TUs: F-N | B-MN | B-CN |
|---|---|---|---|---|---|---|
| 1 clean | 19.31 | 19.58 | 18.85 | 5.22 | 5.51 | 5.16 |
| 2 no-op | 0.011 | 0.006 | 0.018 | 0.027 | 0.012 | 0.035 |
| 3a comment in a leaf source | 0.392 | 0.460 | 0.525 | 0.068 | 0.098 | 0.165 |
| 3b code in a leaf source | 0.481 | 0.463 | 0.548 | 0.119 | 0.087 | 0.174 |
| 3c code in the first library | 0.481 | 0.474 | 0.519 | 0.123 | 0.090 | 0.174 |
| 4b code in a header one TU includes | 0.385 | 0.461 | 0.512 | 0.023 | 0.019 | 0.038 |

- **Clean builds** are the same within noise for all three: the compiler does
  the work.
- **Early cutoff** (3a, 4b with real code) is where Windhover is ahead of both.
- **Meson is faster at no-op and at single-file code edits on tiny TUs.** Its
  no-op is Ninja alone (Meson has no globs to re-check), while Windhover also
  checks its input signatures (Doc 6 §6.4) and globs: about 1 ms per 100
  inputs. On a code edit, Windhover spends about 20 ms of its own (pre-pass,
  signature recording, trace) plus ~5 ms for the `__preserve-mtime` wrapper.
  With real compile times the difference disappears (3b/3c at 201 TUs).
- **Fixed on the way** (found by this comparison): plain binutils `ar` loads
  every plugin in `bfd-plugins` on each run (LLVMgold: ~14 ms per archive);
  Windhover now uses `gcc-ar` / `llvm-ar` like Meson. Signature recording no
  longer re-stats directories thousands of times and only recomputes shadow
  candidates for compiles that ran (30 ms → ~17 ms of overhead on 1,001 TUs).
- The machine is a shared VM; repeated runs moved individual medians by up to
  20%, so only differences larger than that are meaningful.

## After the performance plan (Doc 19, same container)

Medians in seconds, 3 repetitions, tools interleaved; Release windhover with its
patched ninja, GCC 13, Debug (now split DWARF and mold by default). Raw data in
`results/0.0.1-doc19/`. "Before" is the F-N column of the Meson comparison above.

| Scenario | 201 TUs: before | F-N | B-MN | B-CN | 1,001 empty TUs: before | F-N | B-MN | B-CN |
|---|---|---|---|---|---|---|---|---|
| 1 clean | 19.31 | 20.59 | 21.30 | 20.42 | 5.22 | 5.39 | 4.85 | 4.45 |
| 2 no-op | 0.011 | 0.005 | 0.005 | 0.016 | 0.027 | 0.013 | 0.014 | 0.027 |
| 3a comment in a leaf source | 0.392 | 0.017 | 0.522 | 0.534 | 0.068 | 0.029 | 0.081 | 0.158 |
| 3b code in a leaf source | 0.481 | 0.412 | 0.447 | 0.522 | 0.119 | 0.164 | 0.084 | 0.153 |
| 3c code in the first library | 0.481 | 0.515 | 0.554 | 0.526 | 0.123 | 0.133 | 0.080 | 0.145 |
| 4a comment in a header every TU includes | 18.00 | 0.015 | 19.18 | 18.91 | 5.05 | 0.025 | 4.32 | 4.66 |
| 4b code in a header one TU includes | 0.385 | 0.449 | 0.427 | 0.468 | 0.023 | 0.013 | 0.016 | 0.034 |

- **Comment and whitespace edits no longer compile (P3).** A comment in a header
  every TU includes went from a full rebuild (18 s) to 15 ms; in a leaf source
  from 0.39 s to 17 ms. Meson and CMake recompile everything.
- **No-op (P4a)** skips Ninja when the pre-pass proved nothing changed: now as
  fast as Meson at 201 TUs and faster at 1,001 (13 ms vs 14 ms, CMake 27 ms).
- **Links (P1, P2):** mold and split DWARF; linking Windhover itself (Debug) went
  from 0.90 s to 0.10 s. The `app` link here: 29 ms with mold, 80 ms with GNU ld.
- **Not better:** code edits on near-empty TUs (3b/3c at 1,001) are still about
  50 ms behind Meson: the pre-pass and signature recording cost ~25 ms, and GCC's
  split DWARF runs `objcopy` twice per compile. The same `objcopy` cost shows in
  the 1,001-empty-TU clean build (5.4 s vs 4.5-4.9 s). With real code it is in
  the noise (201 TUs).
- Flame graphs of every scenario for all three tools, before and after, are in
  the project's `flamegraph/tool-comparison` and `tool-comparison-after` folders.

Measured elsewhere (not in this table): component builds (P8) cut a body edit in
a common Windhover module from 13 links / 1.65 s to 1 link / 0.73 s; the parallel
no-op stat (P10) took the self-build pre-pass from ~10.4 ms to ~6.1 ms;
critical-path weights (P7) start the 14.6 s `catch_amalgamated.cpp` first
(0.03 s instead of 2.7 s), which shortens clean builds only on machines with
many more cores than this one. PCH code generation for Clang (P6) was tried and
dropped: no measurable change on the self-build (181 s CPU either way).

## Component builds by themselves, and cheaper links

Debug builds with Windhover Clang 23.1.7-3 on 4 cores of a Linux container; medians of 5 edits of a function's code, old and
new Windhover taking turns. "Now" is `link_mode = "auto"`, Windhover Clang's own lld and one linker thread per test.

| abseil 20240722 (221 programs), edit in | before | now |
|---|---|---|
| `raw_logging.cc` | 2.3 s | 0.1 s |
| `cord.cc` | 1.1 s | 0.33 s |
| `cord_test.cc` (a test) | 2.0 s | 2.0 s |
| everything, from nothing | 107.8 s, 115.0 s | 110.6 s, 117.5 s |

Linking all 221 programs, static: mold 2.47 s, mold with one thread each 2.15 s, lld 1.83 s, lld with one thread each
1.43 s. One link alone: windhover (debug) 142 ms with mold, 121 ms with lld, 176 ms with lld on one thread, so only
tests get one thread. Wild 0.11: 78 ms, and libarrow (75 MB) 153 ms against 196 ms with mold.

`wind ahead` (unsaved text compiled while typing, Clang): the build after saving Arrow's `type.cc` 3.54 s to 0.63 s,
protobuf's `descriptor.cc` 2.63 s to 0.24 s, abseil's `cord_test.cc` 3.0 s to
0.2 s. The programs are the same byte for byte.

On Windows (GitHub's runner with 4 cores, medians, 29 December 2026):

- `wind ahead`, the build after saving protobuf's `descriptor.cc`: 2.45 s to 0.5 s with Windhover Clang, 2.5 s to 0.44 s with
  clang-cl. Compiling ahead takes 2 s. With debug information the object holds the compiler's command line, which then has
  one more option; the rest is the same.
- `link_mode = "component"`, edit of a function's code in Windhover's `diag` library, which 13 programs link: 1.88 s to 0.39 s with
  Windhover Clang, 1.15 s to 0.5 s with MSVC. `"auto"` still leaves libraries static there: abseil does not link as DLLs (its
  libraries use each other's variables), and address comparisons such as abseil's type ids would fail without an error.

Tried and left out:

- A personal precompiled header with the headers of the file being edited: with Clang compiles get 0 to 35% faster, 10% in
  the middle, but the objects are not the same as those of a normal build. With GCC 1 to 25%, for 3 to 5 s and 110 to 180 MB
  per file. `ahead` hides the whole compile instead.
- Starting the linker early: lld spends half of a link reading its inputs, which is 12 to 23% of the time from an edit to the
  program. Output that does not depend on timing needs the inputs in order, so about half of that is left, and lld would have
  to be changed for it.
- Patching the program instead of linking it: Wild 0.11, the linker that aims at this, still links in full.
- One program for all tests: an interface change links abseil's tests in 0.7 s instead of 1.4 s, but
  an edit in one test takes 0.68 s to link instead of 0.03 s, and test frameworks that register tests
  globally would run every test in each process.
- `-z defs` on the shared libraries to find missing symbols: abseil's test helpers use GoogleTest symbols
  that only the programs link. The loader is asked instead (as `ldd -r` does), 0.4 s for all 221 programs, only
  after something new needs a symbol.

## No-change builds on Windows (Doc 19 P10)

`spikes/noop/noop.py`: medians of 15 runs in milliseconds, old and new binary taking
turns; GitHub `windows-2022` runner (4 cores), MSVC, Release windhover, near-empty sources.

| Project | Before | After |
|---|---|---|
| 201 sources, 322 recorded files and folders | 15.3 | 9.9 |
| 2,001 sources, 6,082 recorded files and folders | 107.7 | 35.7 |

The same script on Linux (GCC, this container): 4.7 -> 4.5 and 19.5 -> 15.0.

## From a checkout to the first build

Everything that happens once: configuring with CMake, `wind import cmake` (which also asks CMake for
its File API reply), the first plan and the first debug build. Windhover Clang 23.1.7-3, 4 cores, this
container, medians of 3 runs taking turns, 2026-12-26. "Before" is Windhover without the changes below.

| Project | CMake | Windhover, before | Windhover | of that: configure, import, plan, build |
|---|---|---|---|---|
| abseil 20220623 | 7.4 s | 4.3 s | 3.4 s | 0.38, 0.20, 0.05, 2.75 s |
| protobuf 3.21 | 21.5 s | 14.2 s | 14.0 s | 0.51, 0.06, 0.04, 13.40 s |
| leveldb 1.23 | 2.3 s | 1.9 s | 1.8 s | 0.91, 0.03, 0.01, 0.80 s |
| yaml-cpp 0.8 | 1.9 s | 1.4 s | 1.3 s | 0.18, 0.03, 0.01, 1.08 s |

The steps on their own, before -> after:

| Project | import, CMake's reply there | plan, compiler known |
|---|---|---|
| rocksdb 8.9 (224 targets) | 3,110 -> 141 ms | 409 -> 253 ms |
| z3 4.8 (72 targets) | 1,190 -> 114 ms | 178 -> 146 ms |
| abseil (65 targets) | 776 -> 34 ms | 52 -> 38 ms |

- The import looked for globs that match exactly the sources of a target by walking the source tree
  again for every target and pattern. It now lists every folder once.
- Finding a compiler and its linkers takes 0.1 to 0.3 s with GCC, Clang and Windhover Clang. The result is
  kept per user, so that only the first project on a machine pays for it.
- The plan looks up each `#include` once for all targets with the same include folders.
- The CMake run that reads the usage of vcpkg packages takes 0.3 s, once per change of the dependencies.

On Windows (GitHub's windows-2022 runner, 2026-12-26; medians of 3, "next project" of 2):

| Project | CMake configure (Visual Studio) | import, CMake's reply there | plan, compiler known | plan, compiler known to another project |
|---|---|---|---|---|
| rocksdb 8.9 | 10.7 s | 23.5 -> 1.3 s | 1.31 -> 0.94 s | 1.47 -> 0.98 s |
| abseil 20240722 | 6.7 s | 11.9 -> 0.27 s | 0.17 -> 0.16 s | 0.33 -> 0.20 s |

The last column is Windhover Clang; clang-cl gives the same.

The first detection on a machine, measured as the first build of a one-file project with an empty user
cache, takes 0.72 s instead of 19.4 s with Visual Studio 2022 and 0.90 s instead of 15.5 s with the
Visual Studio 18 of windows-2025. Nearly all of it was `vcvarsall.bat` starting PowerShell to set up Visual
Studio's own vcpkg, which Windhover does not use; the environment that Windhover keeps is the same without it.

## Full builds of real projects

Debug, Windhover Clang 23.1.7-3 for both tools, 4 cores, this container. The manifests come from
`wind import cmake`. Medians of 3 runs, Windhover and CMake (Ninja, default linker) taking
turns; rocksdb once each, with its generated `build_version.cc` copied into the project.

| Project | CMake: wall, CPU | Windhover: wall, CPU |
|---|---|---|
| abseil 20220623 (library) | 11.6 s, 45.5 s | 4.9 s, 16.8 s |
| re2 2023-03-01 (with tests) | 7.2 s, 27.6 s | 3.6 s, 11.5 s |
| leveldb 1.23 (library, leveldbutil) | 2.3 s, 8.5 s | 1.5 s, 3.9 s |
| yaml-cpp 0.8 (library, tools) | 2.9 s, 10.8 s | 2.1 s, 6.0 s |
| rocksdb 8.9 (static, shared, tools) | 269 s, 1,066 s | 111 s, 435 s |

The gain comes from `[defaults] std_pch` and from compiling a source once when several targets
use it with the same settings (re2's `util/test.cc`, rocksdb's static and shared library). Before
these changes Windhover was about as fast as CMake on abseil and re2, and re2 was imported as C++20,
which took it longer than CMake.

### With `project_pch`

`import cmake` now also writes `project_pch = true`: headers of the project itself are precompiled.
Old and new Windhover and CMake taking turns, clean builds, wall time; protobuf and flatbuffers are means of 2
runs, the others single runs. (The container was faster than for the tables above and below: compare within a row.)

| Project | Debug: CMake | before | now | Release: CMake | before | now |
|---|---|---|---|---|---|---|
| rocksdb 8.9 (static, shared, tools) | 196 s | 78 s | 36 s | 214 s | 92 s | 50 s |
| protobuf 3.21 (libraries, protoc) | 23.8 s | 15.1 s | 9.1 s | 31.3 s | 22.6 s | 16.6 s |
| flatbuffers 2.0 (library, flatc, tests) | 13.7 s | 10.4 s | 6.0 s | 28.9 s | 19.6 s | 15.3 s |
| bullet 3.24 (libraries) | 9.2 s | 5.4 s | 4.7 s | | | |
| abseil 20220623 (library) | 8.2 s | 3.5 s | 3.6 s | | | |
| re2 2023-03-01 (with tests) | 5.4 s | 2.3 s | 2.2 s | | | |

rocksdb gets nine precompiled headers for its 360 compiles, protobuf four. abseil and re2 get none:
their own headers are small next to the standard library's. flatbuffers defines `_CRT_SECURE_NO_WARNINGS`,
which kept it from `std_pch` before; part of its gain is that. With GCC 13, protobuf's debug build went from
32.1 s to 27.2 s and flatbuffers' from 22.1 s to 19.4 s.

### Projects with small headers

Precompiled headers that add to each other (Clang), one set of them for libraries and programs in debug
builds, and a first build that starts "all.cc" files early. Debug, Windhover Clang 23.1.7-3, 4 cores, clean
builds taking turns; medians of 3 runs, means of 2 for the last four. "Before" is `project_pch` as above.

| Project | CMake: wall, CPU | before | now |
|---|---|---|---|
| abseil 20220623 (library) | 15.1 s, 59.2 s | 6.1 s, 20.5 s | 5.6 s, 17.9 s |
| re2 2023-03-01 (with tests) | 10.8 s, 39.8 s | 4.5 s, 16.1 s | 4.0 s, 14.3 s |
| leveldb 1.23 (library, leveldbutil) | 3.3 s, 11.3 s | 1.8 s, 5.1 s | 1.9 s, 4.9 s |
| yaml-cpp 0.8 (library, tools) | 3.9 s, 14.3 s | 2.6 s, 8.0 s | 2.6 s, 7.8 s |
| googletest 1.14 (with tests) | 58.9 s, 227.7 s | 49.8 s, 180.0 s | 43.7 s, 168.1 s |
| protobuf 3.21 (libraries, protoc) | 48.0 s, 180.4 s | 18.6 s, 69.5 s | 17.4 s, 61.7 s |
| flatbuffers 2.0 (library, flatc, tests) | 22.4 s, 81.7 s | 11.5 s, 43.5 s | 9.5 s, 33.9 s |
| Windhover itself | | 36.9 s, 143.6 s | 32.9 s, 127.2 s |

Release: abseil 9.4 s to 8.5 s; re2, leveldb and yaml-cpp stay within 5%.

Without a gain: instantiating common templates (`std::vector<std::string>` and the like) in the standard
precompiled header saved 3% per compile and cost as much, and leaving rarely used standard headers out of it
saved at most 0.1 s.

### Release builds

The same projects and rules, CMake's Release flags (`-O3`, no debug info), clean builds; wall and
CPU time. "Default" is Windhover's own release configuration (`-O2 -g`), which imports used before
`import cmake` kept CMake's settings. "Unity" adds `unity = { enabled = true }`.

| Project | CMake | Windhover, default | Windhover, as imported | Windhover, unity |
|---|---|---|---|---|
| abseil | 10.0 s, 39.2 s | 5.9 s, 21.0 s | 5.0 s, 18.1 s | 4.5 s, 16.1 s |
| re2 (with tests) | 7.1 s, 26.0 s | 5.0 s, 17.5 s | 4.0 s, 14.2 s | 5.6 s, 14.6 s |
| leveldb | 2.3 s, 8.3 s | 1.9 s, 5.9 s | 1.6 s, 4.8 s | 1.7 s, 4.0 s |
| yaml-cpp | 2.6 s, 9.7 s | 2.3 s, 7.4 s | 1.9 s, 6.2 s | 1.9 s, 4.8 s |
| rocksdb | 231 s, 922 s | 116 s, 456 s | 100 s, 390 s | 42 s, 153 s |

A unity build pays off where a project's own headers are large. re2's includes finding the sources that
clash, which happens in the first build only.

Linking re2's 21 programs with LTO, one or two at a time: 10.2 s and 7.5 s with Windhover Clang (ThinLTO),
35 s and 23 s with GCC 13.

## Full builds on Windows

GitHub `windows-2022` runner (4 cores), old and new Release windhover taking turns, 2 runs each.
The change: targets share one precompiled header of the standard library with MSVC and clang-cl
too, and a step whose outputs do not exist yet starts the compiler without a helper process.

Windhover's own code (`windhover.toml`), seconds before and after:

| Compiler | Debug | Release |
|---|---|---|
| MSVC | 61.2 -> 41.2 | 188.1 -> 168.5 |
| clang-cl (LLVM of the runner) | 64.7 -> 45.3 | 123.8 -> 105.1 |
| Windhover Clang | 65.2 -> 45.3 | 114.5 -> 96.2 |

501 near-empty sources, debug, seconds, next to CMake with Ninja:

| Compiler | CMake | Before | After |
|---|---|---|---|
| MSVC | 6.0 | 6.2 | 5.3 |
| clang-cl | 3.9 | 3.6 | 2.8 |
| Windhover Clang | 3.4 | 3.3 | 2.6 |

On top of that, clang-cl compiles the inline functions of that header once in debug builds
(`-fpch-codegen`; Windhover Clang, medians of 3 to 5 runs): the self-build went from 52.0 s to 48.4 s,
abseil, yaml-cpp and fmt did not change (within 2%). In release it is off: it saved the self-build
4%, but made abseil 13% (18.2 s -> 20.5 s) and yaml-cpp 17% (6.9 s -> 8.1 s) slower.

Tried without a gain on MSVC debug compiles: other compiler options, `/cgthreads`, and 5, 6 or 8
jobs instead of 4. In release, `/Zc:inline` halves the object files but leaves the self-build where
it was (217 s against 218 s). Links and archives are a small part of a full build.

### With `project_pch`

GitHub `windows-2022` runners (4 cores), 2026-12-26. Clean builds taking turns on one machine per row and
configuration, after a build that is not counted; medians of 3 runs, single runs for rocksdb and for
CMake. The machines differ, so compare within a row. "Off" is `project_pch = false`; "Linux version" is
`project_pch` as first made, which left out most sources that reach `<windows.h>`.

| Project | Compiler | Debug: CMake | off | Linux version | now | Release: CMake | off | Linux version | now |
|---|---|---|---|---|---|---|---|---|---|
| rocksdb 8.9 | MSVC | 458 s | 358 s | 297 s | 149 s | 793 s | 677 s | 600 s | 412 s |
| | clang-cl | 336 s | 227 s | 213 s | 169 s | 586 s | 438 s | 416 s | 352 s |
| | Windhover Clang | 305 s | 217 s | 193 s | 149 s | 392 s | 290 s | 272 s | 230 s |
| protobuf 3.21 | MSVC | 85.0 s | 50.3 s | 48.2 s | 26.7 s | 130.2 s | 94.2 s | 93.0 s | 75.5 s |
| | clang-cl | 78.6 s | 36.2 s | 35.7 s | 29.7 s | 108.5 s | 56.2 s | 54.9 s | 44.4 s |
| | Windhover Clang | 71.1 s | 31.7 s | 31.0 s | 24.4 s | 72.1 s | 38.2 s | 37.3 s | 29.8 s |
| flatbuffers 2.0 | MSVC | 36.4 s | 18.7 s | 29.7 s | 11.7 s | 111.5 s | 79.8 s | 90.3 s | 73.4 s |
| | clang-cl | 22.7 s | 9.8 s | 14.2 s | 8.4 s | 39.3 s | 25.1 s | 31.5 s | 24.1 s |
| | Windhover Clang | 37.7 s | 15.6 s | 26.9 s | 12.9 s | 43.2 s | 26.3 s | 33.8 s | 24.3 s |

flatbuffers' "Linux version" is slower than "off" because it left that project without `std_pch` too.
CMake's Release has no debug info; Windhover takes over those settings on import.

The scan behind it takes 1.3 to 1.9 s for rocksdb's 880 files, 1.1 s for protobuf's 380 and 0.4 to 0.7 s for
flatbuffers' 120, and 2 to 3 s more the first time, when Windows has not read the files yet.

## Release builds on Windows

GitHub `windows-2022` runners (4 cores), clean builds that take turns on one machine per compiler
and table; medians of 3 runs, and means of 2 with LTO. "main" is the version before the speed work of
2026-12-25. Both CMake and imported projects build without debug information.

| Windhover's own release build | main | this version | with a unity build |
|---|---|---|---|
| MSVC | 168 s | 148 s | 119 s |
| clang-cl | 171 s | 120 s | 89 s |
| Windhover Clang | 89 s | 58 s | 46 s |

| The same with LTO | main | this version |
|---|---|---|
| MSVC | 377 s | 337 s |
| clang-cl, thin / full | 334 s / 414 s | 198 s / 183 s |
| Windhover Clang, thin / full | 254 s / 312 s | 149 s / 132 s |

| Imported project: CMake, Windhover, unity build | MSVC | clang-cl | Windhover Clang |
|---|---|---|---|
| abseil | 50.9 s, 24.9 s, 22.1 s | 23.4 s, 10.5 s, 9.5 s | 22.9 s, 9.7 s, 8.7 s |
| fmt (with tests) | 106.0 s, 93.1 s, 91.8 s | 31.9 s, 29.6 s, 29.5 s | 29.2 s, 27.2 s, 26.9 s |
| yaml-cpp | 11.8 s, 6.9 s, 5.5 s | 6.5 s, 5.4 s, 3.1 s | 6.2 s, 3.5 s, 2.5 s |
| leveldb | 10.5 s, 6.0 s, 5.1 s | 5.5 s, 2.4 s, 2.2 s | 5.3 s, 2.2 s, 2.0 s |

With full debug information instead of line numbers only (`debug_info = "embedded"`), the self-build
takes 143 s with clang-cl and 73 s with Windhover Clang; with MSVC the two are the same.

Only the LTO links, seconds for 1, 2, 3 and 4 at once: 235, 168, 167, 166 with thin LTO and 305, 172,
140, 127 with full LTO (Windhover Clang); 384, 368, 369, 367 with MSVC.

Tried without a gain worth its price: `-fpch-debuginfo`, `/Zo-`, `/Zc:throwingNew`, `/CGTHREADS`,
and fewer ThinLTO jobs per link.

### The code behind `std::format`, 2026-12-26

MSVC spends 85% of the compile time of Windhover's own release build in its optimizer (806 of 955 s), and 57% of the
code it makes there is a copy of what another source has too. Half of that was `std::format`: 564 functions, 84 KB, in
each of 58 sources. With `std_pch`, Windhover now compiles it in one file per precompiled header. "Before" is PR #30; clean
builds that take turns on one GitHub runner per row (4 cores), means of 2; each runner has its own speed.

| Windhover's own build | Release: before | now | Debug: before | now |
|---|---|---|---|---|
| MSVC, Visual Studio 2022 | 252.9 s | 206.6 s | 62.8 s | 56.7 s |
| MSVC, Visual Studio 2026 | 227.2 s | 177.0 s | 55.1 s | 49.5 s |
| clang-cl 19 | 124.0 s | 124.8 s | 61.7 s | 56.6 s |
| Windhover Clang | 107.0 s | 108.2 s | 55.3 s | 50.2 s |

Clang does this only without optimization. A release build would take 26% less time with it too (clang-cl 119.7 -> 87.9 s,
Windhover Clang 98.1 -> 72.2 s), but Clang inlines `std::vformat`: formatting an int took 50 ns instead of 30 without that.
MSVC calls it in any case. With Visual Studio 2026, over 24 random orders of the functions in the program (order alone moves
the times by up to 17%), medians are the same: `std::format` 215.6 -> 215.1 ns, an int 50.8 -> 50.9 ns, `std::format_to` 86.8 -> 86.7 ns.
With Visual Studio 2022 they are 394.9 -> 396.5, 63.5 -> 63.1 and 147.9 -> 147.9 ns.

`std_pch` also left out every source that includes a header of fmt, because of a macro that only libc++ reads
(`_LIBCPP_REMOVE_TRANSITIVE_INCLUDES`). fmt 11.2 with its tests, medians of 3, first run of each left out where it
found the compiler: MSVC release 61.1 -> 56.8 s, Windhover Clang release 34.7 -> 30.8 s; on Linux with GCC 13 (means of 2)
debug 30.0 -> 27.5 s, release 56.3 -> 53.6 s. spdlog (8 sources): no difference beyond noise. protobuf, which uses neither: unchanged.

What is left is spread thin: strings, paths and containers of the standard library, a few KB per source each, all
functions that the compiler has to see to inline them. Only a unity build shares those.
Tried on abseil, protobuf, fmt and flatbuffers without a gain (within 1% of CPU time where the machine was steady): `/cgthreads1` and
`/cgthreads8`, `/Zc:inline`, `/Zo-`, no `/Z7`, no `/Gw`, `/W3`, no `/showIncludes`, temporary files on another drive,
5 or 6 jobs. Starting `cl` with a precompiled header takes 28 to 35 ms per source.

## Small edits and no-change builds, 2026-12-25

1,001 near-empty translation units (`--size 20,50,10 --empty`), Debug, medians of 5 runs in
milliseconds, 4-core Linux container. Windhover and Meson take turns within a run; "before" and
"after" are separate runs, so Meson is given for the "after" run. Raw data in
`results/0.0.1-rebuild/`.

| Scenario | Windhover Clang 23: before | after | Meson | GCC 13: before | after | Meson |
|---|---|---|---|---|---|---|
| 2 no-op | 8 | 8 | 9 | 8 | 7 | 9 |
| 3a comment in a leaf source | 94 | 12 | 68 | 19 | 12 | 64 |
| 3b code in a leaf source | 86 | 58 | 66 | 112 | 81 | 62 |
| 3c code in the first library | 88 | 62 | 66 | 107 | 79 | 62 |
| 4a comment in a header every TU includes | 2,176 | 13 | 2,220 | 17 | 12 | 3,273 |
| 4b code in a header one TU includes | 54 | 36 | 68 | 9 | 8 | 9 |

Windhover's own source (Windhover Clang, Debug), medians of 5 alternating runs (4 "before" runs for
the code edit; the first one rebuilt everything): a new function in `src/fp/path.cpp`, which
relinks 13 programs, went from 1,224 ms to 788 ms; a comment in `diag/error.hpp`, which nearly
every file includes, from 25.5 s to 10 ms.

- **Not better than Meson:** a code edit with GCC on near-empty files. GCC runs `objcopy`
  twice per compile for split DWARF, which only pays off with real code.

## Small edits on Windows, 2026-12-25

GitHub `windows-2022` runner (4 cores), Debug, medians in milliseconds of 5 runs that take turns
(3 for the wide header in Windhover's own source). "Before" is main, "after" includes the Linux work
above. clang-cl is the one the runner ships.

Windhover's own source:

| Scenario | Windhover Clang 23: before | after | MSVC: before | after | clang-cl: before | after |
|---|---|---|---|---|---|---|
| No change | 18 | 17 | 14 | 13 | 12 | 12 |
| Comment in `src/fp/path.cpp` | 3,885 | 22 | 2,096 | 164 | 3,007 | 113 |
| Code in `src/fp/path.cpp` (relinks 11 programs) | 3,875 | 1,836 | 2,124 | 1,358 | 3,062 | 1,458 |
| Code in `src/cli/main.cpp` (relinks 1) | 2,048 | 1,962 | 2,010 | 1,802 | 1,816 | 1,808 |
| Comment in `diag/error.hpp`, which nearly every file includes | 56,443 | 22 | 67,849 | 573 | 48,221 | 349 |

1,001 near-empty translation units (`--size 20,50,10 --empty`), before / after / Meson:

| Scenario | Windhover Clang 23 | MSVC | clang-cl |
|---|---|---|---|
| 2 no-op | 21 / 21 / 20 | 21 / 20 / 20 | 21 / 22 / 21 |
| 3a comment in a leaf source | 151 / 25 / 101 | 144 / 50 / 110 | 159 / 53 / 108 |
| 3b code in a leaf source | 151 / 116 / 102 | 145 / 112 / 111 | 158 / 124 / 109 |
| 3c code in the first library | 148 / 115 / 101 | 145 / 114 / 109 | 157 / 123 / 109 |
| 4a comment in a header every TU includes | 8,008 / 26 / 6,485 | 12,954 / 118 / 11,113 | 8,751 / 38 / 7,274 |
| 4b code in a header one TU includes | 98 / 66 / 101 | 151 / 116 / 112 | 110 / 71 / 110 |

- **Not better than Meson:** a code edit in a near-empty source, by up to 15 ms.
- MSVC and clang-cl before 21 take longer than Windhover Clang after a comment edit, because Windhover
  writes the new source checksum into every object, library and PDB that holds the old one.

## Test runs (December 2026)

`wind test --no-build` against `ctest -j4`, on a Linux container with 4 cores, GCC 13, Debug.
Seconds of wall time.

| Tests | Windhover before | Windhover now | ctest | meson test |
|---|---|---|---|---|
| 400 empty programs (median of 5 to 7 runs) | 0.39 | 0.21 | 0.84 | 1.70 |
| abseil 20220623, 182 programs (one run each) | 240.6 | 124.2 | 180.5 | not measured |

- **Empty programs:** on Linux the runner polled every 2 ms for a program that had closed its output but
  not exited yet. It now waits on a process descriptor.
- **abseil:** two programs take about 170 to 220 s each, so they decide how long a run takes.
  "Now" has `test.parallel_cases = true` on the 24 programs that take over 2 s, and uses the
  times of the run before (129.1 s without them). ctest had the times of an earlier run too. The
  Windhover and ctest programs come from separate builds of the same sources.
- **After an edit** (`wind test`, build included), with `test.inputs = []` on all abseil
  tests and the program that does not compile here (memory_test) left out: 0.6 s when nothing
  changed, 2.9 s after adding a case to `ascii_test`, 11.0 s after a new function in the library
  behind `pow10_helper_test`, which 3 test programs link. Without the key all 181 run again.

Windows (windows-2022 GitHub runner, 4 cores, MSVC, Debug), medians in seconds:

| Tests | Windhover before | Windhover now | ctest | meson test |
|---|---|---|---|---|
| 200 empty programs (7 runs) | 0.46 | 0.47 | 0.86 | 0.79 |
| one Catch2 program, 40 cases of 0.1 s (3 to 5 runs) | 4.02 | 1.05 | not measured | not measured |

"Now" has `parallel_cases = true` for the Catch2 program; with `inputs = []` a run without changes
takes 0.01 s.

### Fewer and earlier tests, 2026-12-27

abseil 20250814.1 with Windhover Clang, Debug, 4 cores, one run each, `test.inputs = []` on all tests and
`backend = "windhover"`. Its two longest tests take 120 and 99 s.

| `wind test` | Before | Now |
|---|---|---|
| Full build and all 219 tests | 184 s | 148 s |
| A second copy of the folder, everything in the cache (tests only) | 139 s | 0 s |
| After a new function in `str_cat.cc`, 217 tests (without the two longest) | 37 s | 1.4 s |

- The first row builds and starts the longest tests while the rest is still building.
- The last row notes the functions that each test enters: 73 tests were linked again but do
  not run the changed code, 132 were not touched, 12 ran. Noting them costs 0.1 to 0.9 s per
  program, once per change that makes the test run.
- 16 random changes to abseil's sources (most of them a crash in some function) broke tests
  11 times. A full run after each found no failing test that had been left out.
- Left out: starting test programs from a copy that is already running. Starting one takes about 2 ms.

### Tools that find build time, 2026-12-27

Full Debug builds, Windhover Clang, 4 cores, seconds.

| Tool | Project | Before | After |
|---|---|---|---|
| `tune` (`std_pch`) | re2 in C++20 without speed settings | 4.46 | 2.81 |
| `tune` (hint: C++17) | the same, after that | 2.96 | 2.00 |
| `tune` | re2, yaml-cpp and protobuf as `import cmake` writes them | 1.7, 4.7, 7.8 | nothing better found |
| An AI agent with `report` | yaml-cpp | 4.92 | 4.34 |

- `report --against` showed 0.4 and 0.1% for a comment in a header that 48 of re2's files read, and 41%
  for `#include <regex>` there.
- Left out: a tool that removes unneeded includes. 113 lines could go from yaml-cpp's headers and
  11 of 33 from Windhover's, but compiles did not get faster: with precompiled headers
  nothing was left to save, and what one header drops another still includes.

## Small edits, 2026-12-26

The same 1,001 near-empty translation units, medians of 9 runs in milliseconds, 4-core Linux
container, taken as in the section of 2026-12-25. Raw data in `results/0.0.1-rebuild2/`.

| Scenario | Windhover Clang 23: before | after | Meson | GCC 13: before | after | Meson |
|---|---|---|---|---|---|---|
| 2 no-op | 7 | 5 | 8 | 7 | 5 | 8 |
| 3a comment in a leaf source | 11 | 10 | 46 | 11 | 9 | 59 |
| 3b code in a leaf source | 57 | 46 | 47 | 79 | 58 | 61 |
| 3c code in the first library | 57 | 45 | 46 | 78 | 61 | 61 |
| 4b code in a header one TU includes | 33 | 25 | 46 | 8 | 5 | 8 |

- Ninja starts as soon as one input is seen to differ, not once the edit is known to matter; a
  comment edit stops it again.
- Ninja writes thin archives itself (10 ms with `gcc-ar`). GCC leaves split debug information
  in the object, and the `.dwo` is a hard link to it, instead of running `objcopy` twice per
  compile. That also takes a full build with GCC from 4.2 s to 3.3 s (3 runs each).
- **With Windhover's own cache on** a code edit went from 90 ms to 68 ms with GCC. Meson takes 72 ms
  with ccache and 61 ms without a cache.

The same on Windows (GitHub `windows-2022` runner, 4 cores), medians of 9 runs that take turns,
before / after / Meson. clang-cl is the one the runner ships.

| Scenario | Windhover Clang 23 | MSVC | clang-cl |
|---|---|---|---|
| 2 no-op | 21 / 17 / 20 | 20 / 17 / 20 | 21 / 17 / 20 |
| 3a comment in a leaf source | 25 / 23 / 97 | 51 / 37 / 109 | 52 / 36 / 114 |
| 3b code in a leaf source | 111 / 91 / 95 | 111 / 82 / 108 | 127 / 106 / 111 |
| 3c code in the first library | 110 / 90 / 95 | 113 / 85 / 108 | 124 / 104 / 112 |
| 4a comment in a header every TU includes | 26 / 24 / 6,492 | 112 / 102 / 10,852 | 39 / 43 / 6,906 |
| 4b code in a header one TU includes | 63 / 54 / 97 | 112 / 86 / 108 | 67 / 55 / 112 |

- Ninja writes static libraries itself, which took 12 ms with `lib.exe` and `llvm-lib` and takes 2 ms.
- **A little slower than before:** a comment in a header every TU includes with clang-cl, because
  the Ninja that was started early is stopped again.

## All speedups together, 2026-12-26

The pull requests #24 to #30 and #32 were measured one by one. This compares `main` before them with all of
them together and the fixes that came out of this comparison (the Linux runs were made before #32, which is about MSVC). Real projects, both versions taking turns on
the same GitHub runner (4 cores, `ubuntu-24.04` and `windows-2022`), seconds, before / after. Full builds are
medians of 2 or 3 runs, first builds (import, compiler detection, plan, build) are single runs. The
machines differ, so compare within a cell.

| Debug, Linux | First build, GCC | Full build, GCC | From the cache, GCC | First, Windhover Clang | Full, Windhover Clang | From the cache, Windhover Clang |
|---|---|---|---|---|---|---|
| protobuf | 38.2 / 26.7 | 34.4 / 24.4 | 0.48 / 0.82 | 19.9 / 9.9 | 19.6 / 10.0 | 0.35 / 0.38 |
| flatbuffers | 22.5 / 14.3 | 21.9 / 14.4 | 0.77 / 0.35 | 13.4 / 6.6 | 12.7 / 6.4 | 0.52 / 0.16 |
| abseil | 19.2 / 13.5 | 16.5 / 12.7 | 0.51 / 0.46 | 10.6 / 6.5 | 7.9 / 6.1 | 0.43 / 0.36 |
| re2 | 8.2 / 6.6 | 7.3 / 6.3 | 0.26 / 0.23 | 4.5 / 3.7 | 4.0 / 3.6 | 0.19 / 0.17 |

| Debug, Windows | Full build, MSVC | From the cache, MSVC | Full, clang-cl | From the cache, clang-cl | Full, Windhover Clang | From the cache, Windhover Clang |
|---|---|---|---|---|---|---|
| rocksdb | 428 / 172 | 11.0 / 8.5 | 224 / 166 | 6.2 / 4.0 | 201 / 142 | 5.6 / 3.8 |
| protobuf | 35.8 / 19.8 | 2.3 / 1.7 | 29.8 / 23.0 | 1.1 / 1.1 | 37.0 / 25.5 | 1.2 / 1.3 |
| flatbuffers | 28.2 / 10.8 | 0.5 / 0.8 | 30.0 / 15.2 | 0.5 / 0.6 | 22.4 / 11.2 | 0.5 / 0.6 |
| abseil | 10.2 / 10.0 | 1.0 / 0.9 | 12.6 / 12.8 | 0.8 / 1.2 | 14.1 / 14.4 | 1.0 / 1.2 |
| re2 | 7.0 / 6.9 | 0.8 / 0.7 | 7.2 / 7.5 | 0.4 / 0.5 | 5.8 / 6.1 | 0.4 / 0.5 |

| rocksdb, debug, Linux | First build | Full build | From the cache |
|---|---|---|---|
| GCC | 257 / 142 | 258 / 140 | 1.5 / 5.9 |
| Windhover Clang | 82.4 / 35.9 | 81.1 / 35.8 | 0.80 / 0.83 |

| Release, full build | protobuf | abseil |
|---|---|---|
| Linux, GCC | 45.4 / 38.4 | 25.1 / 19.8 |
| Linux, Windhover Clang | 42.3 / 25.3 | 10.0 / 8.0 |
| Windows, MSVC | 91.8 / 73.9 | 23.2 / 23.3 |
| Windows, clang-cl | 54.9 / 42.2 | 11.9 / 12.1 |
| Windows, Windhover Clang | 44.5 / 33.2 | 11.5 / 11.7 |

- First builds on Windows are faster everywhere (abseil with clang-cl 33.5 / 13.7, re2 18.4 / 8.4), mostly through compiler detection.
- **Slower than before:** small projects on Windows pay 0.1 to 0.5 s for choosing the headers to precompile, which shows in
  cached builds and as 1 to 5% of full builds that gain nothing from them (abseil and re2 with the Clangs). Cached builds with GCC
  write its precompiled headers back, which are large: 2 GB for rocksdb.
- MSVC's precompiled headers have 70 to 130 MB each. Windows writes such a file 40 times slower in one call than in pieces of 1 MB.
- After a comment edit in a precompiled header the next compile makes that header again, once: 4.1 s instead of
  0.9 s for rocksdb on Linux.
- Every build was checked: two clean builds, a cached build against the one that filled the cache, and clean builds
  against incremental ones after lines moved in headers gave the same objects. An `#error` in a header failed.

## C++20 modules, 2026-12-26

A generated project of 40 units and a program, Debug, against CMake 4.5.1 with its Ninja generator.
Seconds, CMake / Windhover. Edits are medians of 5 runs, and of 3 for the code edit in an interface;
full builds are single runs (CMake's include configure) and vary by 10% and more.

"Modules" gives every unit an interface; about half the project imports the edited one, directly
or not. "import std" replaces the standard headers of the same
units.

Linux container, 4 cores:

| Scenario | Modules, Clang 23 | Modules, GCC 16 | import std, Clang 23 | import std, GCC 16 |
|---|---|---|---|---|
| Full build | 37.7 / 32.9 | 42.1 / 44.4 | 10.7 / 13.3 | 17.7 / 18.5 |
| No change | 0.13 / 0.004 | 0.10 / 0.005 | 0.09 / 0.005 | 0.09 / 0.003 |
| Code in a source | 1.88 / 1.28 | 1.75 / 1.54 | 1.11 / 0.84 | 1.79 / 1.25 |
| Comment in a source | 1.95 / 0.008 | 1.63 / 0.007 | 1.18 / 0.007 | 2.01 / 0.006 |
| Comment in an interface | 23.8 / 0.007 | 25.1 / 0.007 | | |
| Code in an interface | 25.0 / 20.6 | 25.5 / 26.9 | | |

- Repeated full builds, taking turns: modules with Clang 23 39.7 / 35.3 (best of 2), `import std` with
  Clang 23 14.0 / 12.9.
- **Full builds with GCC 16 take the same time as CMake's.** Medians of builds in turns, without CMake's
  configure: modules 46.4 / 44.9 (4 each), `import std` 19.1 / 18.8 (6 each). Builds of the same tool differ by up to
  15%, so the single runs in the table say nothing about which is faster.
- `-gsplit-dwarf` costs GCC 4.5% per compile and `-pipe` 1% (`import std`, pinned to one core). Without
  `-gsplit-dwarf` the program is 2.3 to 2.7 times as large, code edits here take the same time, and a full
  Debug build of Windhover itself was not faster (80 s against 76 s, single runs with GCC 14).
- A full build from Windhover's own cache takes 0.48 s (modules, Clang 23), 0.27 s (modules, GCC 16)
  and 0.19 s (`import std`, Clang 23).
- Without modules the same units take 18.9 s (Windhover, Clang 23): interfaces that include large
  standard headers of their own cost more than they save in a full build.

Windows, GitHub `windows-2022` runner, 4 cores, Visual Studio 2022 (cl 19.44, clang-cl 19.1.5):

| Scenario | Modules, MSVC | Modules, clang-cl | import std, MSVC |
|---|---|---|---|
| Full build | 52.5 / 47.5 | 80.6 / 72.8 | 13.3 / 12.2 |
| No change | 0.24 / 0.002 | 0.24 / 0.002 | 0.18 / 0.000 |
| Code in a source | 2.34 / 2.09 | 1.98 / 1.75 | 1.17 / 1.04 |
| Comment in a source | 2.38 / 0.10 | 2.13 / 0.06 | 1.17 / 0.03 |
| Comment in an interface | 27.8 / 29.5 | 40.9 / 42.3 | |
| Code in an interface | 27.6 / 29.4 | 41.3 / 41.2 | |

- **Not faster than CMake:** edits in an interface with MSVC and clang-cl before 21, comments included.
  The interface's checksum is in the debug info of every importer, so they compile again.

## CMake, Meson and Windhover, 2026-12-27

`three-tools/compare.py` builds abseil 20250814.1, protobuf 3.21.12 and Apache Arrow 21 (core, compute, CSV, IPC,
JSON and file systems) with each project's own CMake and Meson files, and with the manifest that
`wind import cmake` drafts, unedited. GitHub's 4-core `windows-2022` and `ubuntu-24.04` runners, one machine per
cell of project and configuration, tools taking turns; compare within a row only. Clean builds with configure, seconds,
medians of 3 (debug) or 2 (release and Windhover Clang) runs. CMake 3.31.6, Meson 1.13.1, Ninja 1.13.2.

| Windows, MSVC, debug | CMake | Meson | Windhover | Windhover Clang |
|---|---:|---:|---:|---:|
| abseil | 53.9 | 57.5 | 17.2 | 18.0 |
| protobuf | 90.1 | 89.9 | 27.4 | 26.5 |
| Apache Arrow | 176.0 | 185.5 | 105.3 | 88.3 |

| Windows, MSVC, release | CMake | Meson | Windhover | Windhover Clang |
|---|---:|---:|---:|---:|
| abseil | 42.6 | 46.6 | 21.7 | 15.1 |
| protobuf | 127.5 | 127.6 | 74.6 | 34.8 |
| Apache Arrow | 594.3 | 623.9 | 450.1 | 211.9 |

| Linux, GCC 13, debug | CMake | Meson | Windhover | Windhover Clang |
|---|---:|---:|---:|---:|
| abseil | 23.9 | 21.1 | 12.1 | 4.8 |
| protobuf | 49.6 | 52.4 | 24.7 | 10.5 |
| Apache Arrow | 249.5 | 254.1 | 193.1 | 72.3 |

| Linux, GCC 13, release | CMake | Meson | Windhover | Windhover Clang |
|---|---:|---:|---:|---:|
| abseil | 46.4 | 41.9 | 21.1 | 9.4 |
| protobuf | 71.2 | 69.0 | 43.1 | 18.6 |
| Apache Arrow | 305.3 | 317.2 | 260.8 | 139.7 |

Other steps in debug, seconds, CMake / Meson / Windhover. "Source" and "header" add a function to one source file and to a widely used header:

| | Configure | Nothing changed | Source | Header |
|---|---|---|---|---|
| abseil, Windows, MSVC | 6.6 / 1.9 / 0.9 | 0.060 / 0.046 / 0.018 | 0.8 / 1.0 / 0.2 | 33.7 / 41.4 / 11.8 |
| protobuf, Windows, MSVC | 2.8 / 1.3 / 0.6 | 0.040 / 0.036 / 0.012 | 2.5 / 2.9 / 1.5 | 66.8 / 67.1 / 22.6 |
| Apache Arrow, Windows, MSVC | 4.7 / 3.5 / 0.7 | 0.039 / 0.033 / 0.011 | 2.7 / 6.0 / 2.3 | 140.4 / 151.7 / 88.3 |
| abseil, Linux, GCC | 0.4 / 0.6 / 0.1 | 0.008 / 0.005 / 0.005 | 0.4 / 0.4 / 0.1 | 18.3 / 15.8 / 8.9 |
| protobuf, Linux, GCC | 0.3 / 0.4 / 0.1 | 0.004 / 0.004 / 0.003 | 2.4 / 2.3 / 1.1 | 40.9 / 42.7 / 21.7 |
| Apache Arrow, Linux, GCC | 1.6 / 1.5 / 0.2 | 0.011 / 0.009 / 0.006 | 9.3 / 6.1 / 4.0 | 214.4 / 219.1 / 169.8 |

- Windhover compiles 168 files of protobuf, CMake and Meson 200: files that two targets compile with the same command run
  once. The other projects have the same number of compiles in all three.
- The gain is smallest for Arrow, whose own templates and code generation dominate, and in release builds, where
  the optimizer does.
- The Windhover Clang column uses another compiler than the rest of its row.
- Without the precompiled headers, an earlier version took 5 to 16% longer than CMake with MSVC on these projects (2026-12-26),
  because it passes `/permissive-`.
