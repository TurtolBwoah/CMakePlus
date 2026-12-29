# Contributing to Windhover

## Building Windhover

Windhover bootstraps with CMake (stage B0) and has no dependencies besides a C++23 compiler:
MSVC 19.40+ (Visual Studio 2022 17.10+), GCC 14+, or Clang 18+ with libc++.

```console
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release
```

On Linux and macOS: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build`.
The build produces `wind` and `ninja` side by side in `build/bin/`.

Try it on the example: `build/bin/Release/wind -C examples/skeleton build`.

Windhover also builds itself from the `windhover.toml` in the repository root (stage B2):

```console
build/bin/wind build -c release   # out/release/bin/wind
build/bin/wind test -c release    # the unit tests
```

`ctest -L slow` runs the self-hosting check: the CMake-built binary builds Windhover (stage 2),
stage 2 rebuilds it (stage 3), both pass the unit tests, and the two binaries must be
bitwise identical.

Release packages: `python3 tools/package.py --build build [--config Release] --out dist` installs
the build into a zip (`windhover-<version>-<os>-<arch>.zip`: `bin/wind`, `bin/ninja`,
licenses) with a `.sha256`, and for Windows also writes the scoop manifest and the winget
manifests. Pushing a `v*` tag runs `.github/workflows/release.yml`, which attaches them to a
draft GitHub release; running that workflow by hand with "publish" ticked releases them directly.
`install.sh` and `install.ps1` download from those releases; `python3 tools/test_install.py dist`
tries them on local zips.

## Repository layout

| Path | Content |
|---|---|
| `src/<module>/` | One static library per module (`diag`, `platform`, `fp`, `manifest`, `toolchain`, `model`, `graph`, `exec`, `export`, `cli`). Layering rules: `tools/layers.toml`, checked by `tools/check_layering.py`. |
| `third_party/` | Vendored, pinned dependencies: toml++, BLAKE3, Catch2, Ninja |
| `tests/unit/` | Catch2 tests, one executable per module |
| `tests/manifest/format-1/` | Manifest conformance corpus with golden diagnostics |
| `tests/integration/` | End-to-end tests driving the `wind` binary |
| `examples/` | Example projects |
| `docs/assessment/` | The design: architecture, plan and open questions |
| `docs/design/` | Architecture decision records (ADRs) |
