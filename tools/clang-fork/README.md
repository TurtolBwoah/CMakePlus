# Windhover Clang

Windhover Clang is the compiler Windhover uses by default on Linux x64 and Windows x64. It is upstream
LLVM/Clang 23.1.7 with the small patches in `patches/` (Linux, since build 4), each of which does nothing
unless Windhover passes its option, built so that it compiles faster:

- **PGO**: an instrumented Clang builds Windhover itself (Debug and Release; C++23, the
  standard library, C in zstd and BLAKE3, the Catch2 amalgamation) and, since build 4, Windhover
  and protobuf the way users build: with Windhover and its precompiled headers (`train.sh`).
  Clang is then rebuilt with that profile.
- **Context-sensitive PGO** (since build 2): that PGO-optimized Clang is instrumented again
  after inlining, does the same builds once more, and the two profiles are merged. Branch and
  layout decisions then see each inlined copy of a function separately.
- **ThinLTO** across all of Clang.
- **BOLT** (since build 4, Linux): the finished Clang is instrumented once more, and BOLT lays its
  machine code out in the order it runs, with never-run blocks elsewhere. This replaces
  `-fsplit-machine-functions` of builds 2 and 3.
- **Large pages** (since build 4, Linux): BOLT puts the hot code at a 2 MB boundary, so newer
  kernels (seen with 6.18 and ext4) map it with 2 MB pages by themselves.
- **A fixed address** (since build 4, Linux): Clang and lld are not position-independent, which
  saves fixing up 160,000 addresses at every start. The price is that their own code is not at a
  random address, a protection that matters little for a compiler.
- **mimalloc** linked in as the allocator. Clang allocates a lot, and mimalloc alone
  saves 10-13% compile time.
- **X86 target only**, which gives a smaller binary.
- **lld included** (since build 3), from the same LLVM version, with mimalloc. Link-time
  optimization needs it (an older lld rejects Clang 23's LTO objects), and few systems have it.
- **For Windhover's other features** (since build 4, Linux): the profile runtime and `llvm-profdata`, and
  the [TPDE](https://github.com/tpde2/tpde) code generator as a plugin (`lib/kestrel/`,
  with the patches in `tpde/`).
- **Function edits** (since build 5, Linux): the plugin in `edit/`, which compiles only the edited functions of a source.
  Build 5 has the same `clang` and tools as build 4.

Without those options the code it produces is the same as upstream Clang 23.1.7's (checked below),
so switching compilers changes build time and nothing else.

Users get it with `wind toolchain install`, or by answering yes when a build offers it.
A no is asked once more ("are you sure? it is heavily recommended") and then remembered.
See `docs/guide/commands.md`.

## Results

### Build 4 (23.1.7-4) vs build 3

Build 3 has build 2's clang. 4-core Linux VM; the VM's speed drifts by 10% and more, so builds alternate
or run side by side, and the fastest run counts.

| | Build 3 | **Build 4** | |
|---|---|---|---|
| protobuf 33.2 with Windhover (precompiled headers), clean debug build, best of 4, wall | 45.6 s | **41.6 s** | -9% |
| the same, CPU | 167.0 s | **152.9 s** | -8% |
| fmt's tests with CMake, Debug, all compiles, CPU, best of 2 | 39.3 s | **38.3 s** | -2.5% |
| fmt's tests with CMake, Release, all compiles, CPU, best of 2 | 81.2 s | **79.3 s** | -2.3% |
| Windhover with CMake, Debug, all compiles, CPU, best of 2 | 169.0 s | **168.7 s** | -0.2% |
| an empty file | 6.3 ms | **5.3 ms** | -16% |

7 files of fmt, protobuf and Windhover compiled one at a time (`-O0 -g` and `-O2`, 5 and 4 rounds) take 4.5 to 5.1%
less CPU time, debug compiles with a precompiled header 6 to 8% less. protobuf is in the training, fmt is not.

Same output: all 183 Release objects of Windhover and all 50 of fmt are byte-identical between the two builds.

### Build 2 (23.1.7-2) vs build 1 (23.1.7)

This VM's run-to-run noise on a full build is 5-8%, larger than the differences between
the candidates, so they were compared on single compiles instead: 4 heavy files (Windhover's
`manifest.cpp` and the Catch2 amalgamation, fmt's `chrono-test.cc` and `format-test.cc`,
which training never saw), each at `-O3` and at `-O0 -g`, one compile at a time, all
compilers interleaved, 15 rounds. CPU seconds, minimum over rounds, geometric mean over the
8 compiles, against two references with build 1's recipe (the published archive and a
fresh rebuild, which agree within 0.5%):

| Candidate | vs build 1 |
|---|---|
| **Context-sensitive PGO + hot/cold splitting** (shipped) | **-5.5%** (median: -5.0%) |
| Context-sensitive PGO alone | -3.0% |
| mimalloc 3.7.2 instead of 2.2.4 | -3.6%, but nothing on top of the shipped pair (10 more rounds) |
| Hot/cold splitting alone | +5% (5 rounds) |
| mimalloc 2.2.7 | +6% (5 rounds) |
| `-march=x86-64-v3` (AVX2) | -0.6% (median +1%): no gain, so no per-CPU builds |

Full clean builds, build 1 vs build 2, best of 3, wall seconds (noisy, see above):

| Project | Config | Build 1 | **Build 2** | |
|---|---|---|---|---|
| fmt 12.1.0 (tests) | Debug | 16.0 | **15.9** | -1% |
| fmt 12.1.0 (tests) | Release | 30.9 | **29.5** | -5% |
| Windhover | Debug | 39.5 | **37.5** | -5% |
| Windhover | Release | 56.6 | **52.3** | -8% |

Same output: all 152 Release objects of Windhover and all 50 of fmt are byte-identical
between the two builds.

### Build 1 vs other compilers

Same 4-core Linux VM, clean builds with Ninja, best of 2 runs, wall seconds.

| Project | Config | Plain Clang 23 | Official LLVM 23 release | **Windhover Clang** | vs plain | vs official |
|---|---|---|---|---|---|---|
| fmt 12.1.0 (tests) | Debug | 20.8 | 16.0 | **14.6** | -30% | -9% |
| fmt 12.1.0 (tests) | Release | 41.4 | 31.7 | **28.7** | -31% | -10% |
| Windhover | Debug | 53.2 | 41.2 | **38.8** | -27% | -6% |
| Windhover | Release | 85.7 | 59.9 | **55.3** | -35% | -8% |

For scale, GCC 13.3 (what Windhover falls back to on Linux) builds the fmt tests in 29.5 s
(Debug) and 58.1 s (Release): Windhover Clang is about twice as fast.

- *Plain Clang 23* is a Release build of the same source with the host compiler (stage `s1` of builds 1 to 3):
  what you get when you build Clang yourself or from many distributions.
- *Official LLVM 23 release* is `LLVM-23.1.7-Linux-X64.tar.xz` from the LLVM GitHub
  release, which LLVM itself already builds with PGO and BOLT. It is the hardest bar.
- *fmt 12.1.0* (its tests) was never used for training, so it shows that the gain is not
  specific to Windhover.
- **Same output**: all 50 Release objects of fmt are byte-identical between plain Clang, the
  official release and Windhover Clang (ignoring the `.comment` version string). For Windhover,
  139 of 154 are identical; the other 15 are 13 test objects that embed their build
  folder's path (each compiler built in its own folder in that run; `bench.sh` now uses one
  folder) and 2 LLVM-bitcode probes from CMake's LTO check.

## How it is built

```sh
tools/clang-fork/build.sh /tmp/llvm      # ~3 h on 4 cores, ~50 GB disk, 15 GB RAM
tools/clang-fork/bench.sh /tmp/bench 2 official=/tmp/llvm/s1/bin mine=/tmp/llvm/pkg/kestrel-clang-23.1.7-5-linux-x64/bin
BENCH_SRC=/path/to/fmt tools/clang-fork/bench.sh /tmp/bench-fmt 2 ...
```

`build.sh` runs resumable stages (`s1` the official LLVM release as the tools, `s2` instrumented,
training, `s2cs` context-sensitive instrumented, second training, mimalloc, `s3` CS-PGO + ThinLTO +
mimalloc, `bolt`, lld, TPDE, `edit`, packaging) and writes `kestrel-clang-23.1.7-5-linux-x64.tar.xz`
and its `.sha256`. The `-5` is our build number of LLVM 23.1.7 (`BUILD` in `build.sh`);
bump it whenever the recipe changes, so installs of the old build are not reused. The archive holds `clang`
(also as `clang++` and `clang-cpp`), `lld`/`ld.lld`, `llvm-ar`/`llvm-ranlib`, `llvm-profdata`, Clang's
resource headers and profile runtime, the TPDE and function-edits plugins, and the licenses. It uses the system's
libstdc++, like the official release.

Publishing a new version: upload the archive to a GitHub release named
`clang-<version>-<build>` (e.g. `clang-23.1.7-2`),
then set `kTunedClangVersion` (`src/toolchain/include/windhover/toolchain/toolchain.hpp`)
and `kSha256` (`src/cli/clang.cpp`). `WINDHOVER_CLANG_URL` and `WINDHOVER_CLANG_SHA256`
override both for testing.

## Windows

`build-windows.sh` is the same recipe for Windows x64 (CS-PGO + ThinLTO, trained on Windhover
builds with clang-cl), with LLVM's built-in rpmalloc allocator instead of mimalloc and without
BOLT and the fixed address (Linux only). The `clang-fork-windows` GitHub workflow runs it as four
chained jobs (`s1`, `pgo`, `cs`, `final`; each must fit in the 6-hour job limit), then times the
result against the official LLVM release and Visual Studio's clang-cl with `bench-windows.py`, and
checks that the objects match the official release. It uploads
`cmakeplus-clang-23.1.7-3-windows-x64.zip` (`clang-cl.exe`, the resource headers, and since build 3
`lld-link.exe` and `llvm-lib.exe`) as a workflow artifact, which goes into the GitHub release of its
build number. Its checksum goes in the Windows `kSha256` in `src/cli/clang.cpp`. Dispatching
the workflow with `resume_run=<run id>` starts at the `cs` stage with that run's artifacts,
and
`measure_run=<run id>` only measures that run's zip again. `reuse_release=23.1.7-2` keeps the
clang-cl of that release and builds only lld and the zip.

Windows stays at build 3: training on builds with precompiled headers as well changed single compiles by
0.6% and clean builds by 0.3%, and BOLT, the fixed address and TPDE are for Linux.

Windows results (GitHub `windows-2022` runner, 4 vCPUs, two measuring runs; clean Release build
of Windhover with CMake, and four heavy Windhover files compiled alone, best of 9):

| | official LLVM 23.1.7 | Windhover Clang 23.1.7-2 | VS 2022 clang-cl 19.1.5 |
|---|---|---|---|
| clean build (s) | 127.8 / 186.1 | 103.0 / 138.3 (-19% / -26%) | 118.2 / 165.7 |
| single compiles (s) | 22.0 / 28.4 | 18.0 / 22.3 (-18% / -22%) | 20.9 / 26.6 |

With `/Brepro`, the objects' code and data match the official release; only the compiler
identification record in `.debug$S` differs. The zip is 59 MB (39 MB before lld-link and llvm-lib) and `clang-cl.exe` needs no
runtime DLLs (static CRT, which rpmalloc requires).

## Tried and left out

- **BOLT on functions that are already split.** BOLT skips those (3,572 in Clang), so `s3` is linked
  without `-fsplit-machine-functions`. Instrumenting all of Clang takes 14 GB and more; `build.sh`
  leaves out the functions that the training never ran.
- **Large pages for Clang's heap** (`MIMALLOC_ALLOW_LARGE_OS_PAGES=1`): no difference (5 rounds).
- **One compiler process for many files**: 21 protobuf files in one `clang -cc1` took 14.1 s of CPU,
  21 separate compilers 12.4 s. Starting a compiler and opening the precompiled header is 0.036 s.
- **Control height reduction (CHR)** is turned off in the final link: with the
  context-sensitive profile it ran for over 25 minutes on one ThinLTO module without
  finishing. Off, the link takes the usual ~20 minutes, and the measurements above are
  with it off.
- **Per-CPU (AVX2) builds**: no measurable gain (table above); Clang's hot code is branchy
  and does not vectorize.

## Not done yet

- macOS builds.
- Hosting: the release download needs the repository (or a mirror) to be public.
