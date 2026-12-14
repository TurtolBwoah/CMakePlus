# CMake+ Clang

CMake+ Clang is the compiler CMake+ uses by default on Linux x64. It is upstream
LLVM/Clang 23.1.7 with **no source changes**, built so that it compiles faster:

- **PGO**: an instrumented Clang builds CMake+ itself (Debug and Release; C++23, the
  standard library, C in zstd and BLAKE3, the Catch2 amalgamation). Clang is then rebuilt
  with that profile.
- **ThinLTO** across all of Clang.
- **mimalloc** linked in as the allocator. Clang allocates a lot, and mimalloc alone
  saves 10-13% compile time.
- **X86 target only**, which gives a smaller binary.

The code it produces is the same as upstream Clang 23.1.7's (checked below), so switching
compilers changes build time and nothing else.

Users get it with `cmakeplus toolchain install`, or by answering yes when a build offers it.
A no is asked once more ("are you sure? it is heavily recommended") and then remembered.
See `docs/guide/commands.md`.

## Results

Same 4-core Linux VM, clean builds with Ninja, best of 2 runs, wall seconds.

| Project | Config | Plain Clang 23 | Official LLVM 23 release | **CMake+ Clang** | vs plain | vs official |
|---|---|---|---|---|---|---|
| fmt 12.1.0 (tests) | Debug | 20.8 | 16.0 | **14.6** | -30% | -9% |
| fmt 12.1.0 (tests) | Release | 41.4 | 31.7 | **28.7** | -31% | -10% |
| CMake+ | Debug | 53.2 | 41.2 | **38.8** | -27% | -6% |
| CMake+ | Release | 85.7 | 59.9 | **55.3** | -35% | -8% |

For scale, GCC 13.3 (what CMake+ falls back to on Linux) builds the fmt tests in 29.5 s
(Debug) and 58.1 s (Release): CMake+ Clang is about twice as fast.

- *Plain Clang 23* is a Release build of the same source with the host compiler (stage `s1`):
  what you get when you build Clang yourself or from many distributions.
- *Official LLVM 23 release* is `LLVM-23.1.7-Linux-X64.tar.xz` from the LLVM GitHub
  release, which LLVM itself already builds with PGO and BOLT. It is the hardest bar.
- *fmt 12.1.0* (its tests) was never used for training, so it shows that the gain is not
  specific to CMake+.
- **Same output**: all 50 Release objects of fmt are byte-identical between plain Clang, the
  official release and CMake+ Clang (ignoring the `.comment` version string). For CMake+,
  139 of 154 are identical; the other 15 are 13 test objects that embed their build
  folder's path (each compiler built in its own folder in that run; `bench.sh` now uses one
  folder) and 2 LLVM-bitcode probes from CMake's LTO check.

## How it is built

```sh
tools/clang-fork/build.sh /tmp/llvm      # ~3 h on 4 cores, ~30 GB disk, 15 GB RAM
tools/clang-fork/bench.sh /tmp/bench 2 plain=/tmp/llvm/s1/bin mine=/tmp/llvm/s3/bin
BENCH_SRC=/path/to/fmt tools/clang-fork/bench.sh /tmp/bench-fmt 2 ...
```

`build.sh` runs resumable stages (`s1` plain, `s2` instrumented, training, mimalloc, `s3`
PGO + ThinLTO + mimalloc, packaging) and writes
`cmakeplus-clang-23.1.7-linux-x64.tar.xz` and its `.sha256`. The archive holds `clang`
(also as `clang++` and `clang-cpp`), `llvm-ar`/`llvm-ranlib`, Clang's resource headers, and
the LLVM and mimalloc licenses. It uses the system's libstdc++ and linker, like the official
release.

Publishing a new version: upload the archive to a GitHub release named `clang-<version>`,
then set `kTunedClangVersion` (`src/toolchain/include/cmakeplus/toolchain/toolchain.hpp`)
and `kSha256` (`src/cli/clang.cpp`). `CMAKEPLUS_CLANG_URL` and `CMAKEPLUS_CLANG_SHA256`
override both for testing.

## Tried and left out

- **BOLT**. Instrumenting Clang for BOLT needs more than 15 GB of RAM (the build VM was
  killed). Sampling-based BOLT works without that, but this VM has no hardware branch
  sampling (LBR), and BOLT from plain time samples made Clang 3-8% *slower*. Worth
  another try on hardware with LBR (`perf record -b`), on top of what is here.
- **Source patches to Clang**. Each one has to be carried to every new LLVM version, and
  the build changes above give the large gains without any.

## Not done yet

- Windows and macOS builds (the toolchain is only offered on Linux x64).
- Hosting: the release download needs the repository (or a mirror) to be public.
