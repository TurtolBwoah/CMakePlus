# Contributing to Windhover

## Building Windhover

You need CMake and a C++23 compiler: Visual Studio 2022 17.10, GCC 14 or Clang 18 with libc++, or newer. Everything else is in
the repository.

On Windows:

```console
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release
```

On Linux and macOS:

```console
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -LE slow
```

`wind` and `ninja` end up in `build/bin/` (`build\bin\Release\` on Windows). Try them on an example:

```console
build/bin/wind -C examples/skeleton build
```

Windhover also builds itself, from the `windhover.toml` in the repository root:

```console
build/bin/wind build -c release   # out/release/bin/wind
build/bin/wind test -c release    # the unit tests
```

`ctest -L slow` checks that: the `wind` that CMake built builds Windhover, the result builds it once more, and the
two binaries must be identical.

## Before you open a pull request

- Run the tests. A new manifest key, command, option or error code also needs a line in the docs, and a test fails without it.
- Comments say why, not what. Leave out what a C++ developer can see from the code.
- "Doc 7 §7.5" in a comment means section 7.5 of document 7 in `docs/assessment/`, the original plan.

## Making a release

`python3 tools/package.py --build build [--config Release] --out dist` installs
the build into a zip (`windhover-<version>-<os>-<arch>.zip`: `bin/wind`, `bin/ninja`,
licenses) with a `.sha256`, and for Windows also writes the scoop manifest and the winget
manifests. Pushing a `v*` tag runs `.github/workflows/release.yml`, which attaches them to a
draft GitHub release; running that workflow by hand with "publish" ticked releases them directly.
`install.sh` and `install.ps1` download from those releases; `python3 tools/test_install.py dist`
tries them on local zips.

## Repository layout

| Path | Content |
|---|---|
| `src/<module>/` | One static library per module, see below |
| `third_party/` | Copies of toml++, BLAKE3, Catch2, Ninja, zstd and Flamegrapher's header |
| `tests/unit/` | Catch2 tests, one executable per module |
| `tests/manifest/format-1/` | Manifest conformance corpus with golden diagnostics |
| `tests/integration/` | End-to-end tests driving the `wind` binary |
| `tests/oracle/` | Random edits, each compared with a clean build |
| `tests/fuzz/` | Fuzz tests of everything that parses a file |
| `examples/` | Example projects |
| `bench/` | [Benchmarks](bench/README.md) |
| `docs/guide/`, `website/` | The docs and the website |
| `docs/design/` | Why things are the way they are: decision records (ADRs) and notes |
| `docs/assessment/` | The original plan |
| `tools/` | Checks for CI, packaging, and the recipe of [Windhover Clang](tools/clang-fork/README.md) |

A build goes through the modules in this order:

| Module | What it does |
|---|---|
| `cli` | The commands |
| `manifest` | Reads `windhover.toml` and `windhover.build` |
| `toolchain` | Finds the compiler and knows its options |
| `pkg` | vcpkg, pkg-config and CMake packages |
| `model` | Works out the settings of every target |
| `graph` | Plans the steps |
| `exec` | Runs them with Ninja, and decides which ones can be skipped |
| `cache` | The build cache |
| `testrun`, `profile`, `export` | Runs tests, reports times, writes files for editors and imports CMake projects |
| `diag`, `platform`, `fp` | Error messages, the operating system, and hashes and paths. All others use them. |

A module may only use modules in a lower layer. The layers are in `tools/layers.toml`, and `tools/check_layering.py`
checks them.
