# CMake+

**A simple, fast C++ build system for Windows, Linux and macOS, with vcpkg. Builds for Android, iOS, WebAssembly and more.**

> CMake+ is an independent project. It is not affiliated with or endorsed by Kitware, Inc.
> "CMake" is a trademark of Kitware.

CMake+ replaces `CMakeLists.txt` and the configure step with one declarative file,
`cmakeplus.toml`:

```toml
format = 1

[project]
name = "hello"

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
```

```console
> cmakeplus build
building hello (debug) with MSVC 19.44.35207 (toolset 14.44.35207, Windows SDK 10.0.26100.0)
[1/2] CXX src/main.cpp
[2/2] LINK out/debug/bin/hello.exe
```

## Status

**Pre-release (v0.0.x): milestones M1 to M5 are largely done on Linux; the Windows parts await testing on Windows.** This is early software: it builds real
multi-target MSVC projects and consumes vcpkg packages. Compile caching works through
sccache or ccache (`[cache] backend = "sccache"`), including a shared team cache
(`remote = "s3://bucket/prefix"`: CI writes, developers read), or through CMake+'s own cache
(`backend = "cmakeplus"`, local, with an optional shared HTTP remote such as bazel-remote; with GCC and Clang its keys do not depend on the checkout path, so CI results fit every developer checkout). See the [roadmap](docs/assessment/12-roadmap.md) and the
[M1 checklist](docs/assessment/16-first-milestone-checklist.md).

What works today:

- A `cmakeplus.toml` subset: `[project]`, `[configs.*]` (with `inherits`), `[defaults]`,
  `[toolchain] prefer`, and `[target.*]` with `type` (`executable`, `static`, `shared`, `test`),
  `sources`/`exclude` globs, `deps`/`public_deps`, `includes`, `defines`, `compile_options`,
  `link_options`, `link_libraries`, `public`/`private`/`interface` subtables, `output_name`,
  `subsystem`, `[[target.*.when]]` conditionals (`cfg = 'all(windows, config = "release")'`)
  `[target.*.test]` and `[workspace] members` (multi-directory projects with one manifest
  per directory), and `[[target.*.generate]]` steps with `[tools]` or in-project `host_tool`
  generators (generated headers and sources, write-if-changed), and vcpkg packages through
  `[dependencies]` and `packages = ["fmt"]`. Mistakes get precise errors with a source snippet and a "did you mean".
  Editors complete and check the manifest with the JSON Schema in
  `schemas/cmakeplus-1.schema.json`: put `#:schema <path or URL of that file>` on the
  first line of `cmakeplus.toml` (Taplo, Even Better TOML in VS Code).
- [Build scripts](docs/guide/scripting.md): a `cmakeplus.build` file in place of the TOML, or next to it,
  with variables, functions, loops, conditions and `-D` options (`examples/script`).
- vcpkg: cmakeplus writes `vcpkg.json` and a triplet matching the project's compiler and
  runtime, runs `vcpkg install` only when the dependencies changed, and reads each package's
  include dirs, defines and libraries from its CMake config once (cached), so no CMake is
  written by hand. `cmakeplus deps` shows what each package contributes. DLLs of DLL
  triplets are copied next to the programs that need them, and a dependency built for
  another runtime is reported before linking instead of as LNK2038.
- Faster builds: `pch = "src/pch.h"` precompiles a header and force-includes it into the
  target's C++ files (`pch_reuse_from` shares one between targets with the same flags);
  `std_pch = true` does the same for the standard headers the sources include, with no
  header to write, and `project_pch = true` for the project's own headers that many sources
  include; `import_std = true` lets sources `import std;` (C++23), with the std module
  built once per set of flags; and
  `unity = { enabled = true }` in a config compiles C++ sources in stable chunks
  (`unity_exclude` opts a file out). `compile_commands.json` still lists every source.
- C++20 modules: list the `.cppm` or `.ixx` files as sources. There are no scanning steps, and
  with GCC and CMake+ Clang a comment in an interface recompiles nothing.
- `cmakeplus test` builds and runs test targets in parallel, with timeouts, labels and a
  JUnit report.
- MSVC discovery without a developer prompt (vswhere + a cached `vcvarsall` capture), or
  the environment of an already open developer prompt.
- clang-cl on Windows (`[toolchain] prefer = ["clang-cl"]` or `CMAKEPLUS_TOOLCHAIN=clang-cl`),
  with lld-link and llvm-lib when installed, against the same MSVC headers and vcpkg packages.
- `cmakeplus ide vs` writes Visual Studio "Open Folder" files: Build runs cmakeplus, F5
  debugs any program or test, IntelliSense gets the include folders and defines.
- Its own build cache (`[cache] backend = "cmakeplus"`): compiles, archives and full links
  are restored from a local content-addressed store. Every blob is verified on restore, and
  a new header that would shadow a cached dependency is detected. A clean rebuild of a
  212-step project takes 0.6 s instead of 19 s.
- `cmakeplus import cmake <build-dir>` drafts a `cmakeplus.toml` from a configured CMake
  build tree (CMake File API): targets, sources (as globs where exact), public/private
  includes and defines, dependencies, tests and vcpkg packages, with TODO comments for what
  it can't carry over (custom commands, `configure_file`, platform conditions).
- Early cutoff: an edit that leaves an object file unchanged (a comment, say) skips the
  archive and link steps after it.
- Usage-requirement propagation like modern CMake (public/private/interface), with
  deterministic link order.
- Builds run on a pinned, vendored Ninja. `compile_commands.json` is written for clangd.
- A no-op build skips resolve and plan entirely (one hash check).
- Editing a DLL's implementation does not relink its consumers when the import library is
  unchanged (early cutoff).
- GCC, Clang and Intel's compiler on Linux, and Xcode's Clang on macOS.
- `cmakeplus --platform android-arm64 build` (or `ios`, `linux-riscv64`, `emscripten`, `wasi`, ...)
  builds for another system and `test` starts the tests in an emulator, a simulator or on a
  device: see [other systems and compilers](docs/guide/platforms.md).

Not yet: `[configs] link` options, `[toolchain]` version pins and `[pools]`. Using one
of these keys gives error E0004 ("not implemented yet") rather than being ignored.

**User guide:** [docs/guide](docs/guide/index.md): getting started, the manifest reference,
every command, vcpkg, caching, faster builds and migrating from CMake.

## Commands

| Command | What it does |
|---|---|
| `cmakeplus build [-c <config>] [-j N] [-k] [--explain] [--flamegraph[=<file>]] [--time-trace[=off]] [targets...]` | Build (default command). The default config is the first one declared, else `debug`. `--explain` prints why each step runs. `--flamegraph` writes a flame graph after the build as a [Flamegrapher](https://github.com/TurtolBwoah/Flamergrapher) file (default `out/<config>/build.flamegraph`; a `.svg`/`.html`/`.png` name is converted): targets stacked on the whole build, then folders and files, each as wide as its latest step time; open it with `flamegrapher <file>` to zoom, search and see each frame's time and steps. If Flamegrapher is missing, CMake+ offers to install it first (`--install-flamegrapher` skips the question). `--time-trace` (Clang and clang-cl) compiles with `-ftime-trace` so `report` lists the most expensive headers and the flame graph shows each file's includes and code generation above it; it stays on for the config until `--time-trace=off`, and traced compiles are not cached. |
| `cmakeplus test [-c <config>] [-j N] [-l <label>] [--junit <file>] [tests...] [-- args]` | Build the selected test targets, run them in parallel and report. Exit code 4 when a test fails. |
| `cmakeplus clean [-c <config>] [--all]` | Remove the outputs of one config, or `out/` and `.cmakeplus/` entirely |
| `cmakeplus deps [show\|install]` | Show what each vcpkg package contributes (includes, defines, libraries), or force a `vcpkg install` |
| `cmakeplus explain [-c <config>] <file or target>` | What a file is in the build (source and the `sources` pattern that listed it, header and the compiles that read it, output and its action) and whether building it would do work, with the reasons. Builds nothing. |
| `cmakeplus report [-c <config>] [--top N] [--pch] [--flamegraph[=<file>]]` | Where the build time goes: the last build's wall time and parallelism, the slowest compiles and links, time per target, and the critical path of a full build. Every build that runs steps also writes a Chrome trace to `out/<config>/trace.json` (open it in [Perfetto](https://ui.perfetto.dev)). `--pch` suggests a precompiled header per target. |
| `cmakeplus pch <target> [--apply]` | Show the suggested precompiled header of a target, or write it next to its sources and set `pch = ...` in the manifest |
| `cmakeplus templates [<target> [--apply]] [--top N] [-c <config>]` | List the template instantiations that many compiles repeat (after a Clang `--time-trace` build). `--apply` instantiates a target's in one source file and declares them `extern template` in its headers, only if that measurably saves compile time and the project still builds |
| `cmakeplus check --unity [-c <config>]` | Compile every unity chunk, and every chunk member on its own, in throwaway folders and report code that is not unity-safe (name collisions, missing includes), with a `unity_exclude` suggestion |
| `cmakeplus explain --cache [-c <config>]` | What CMake+'s own cache stores, why the other steps are not cached, and which machine-specific paths its keys contain |
| `cmakeplus explain <code>` | What an error or warning code such as `E0101` means and how to fix it (every error ends with a pointer to this) |
| `cmakeplus check --std-pch [-c <config>]` | List `#define`, `#undef` and `#pragma pack` lines that come before a standard include; with `std_pch = true` they would no longer affect the standard headers |
| `cmakeplus doctor` | Show the selected toolchain, Ninja, Defender real-time scanning and Dev Drive status |
| `cmakeplus graph [--dot]` | Print the planned actions, or the target graph as Graphviz DOT |

Outputs go to `out/<config>/`: executables and DLLs in `bin/`, static and import libraries
in `lib/`, objects in `obj/<target>/`. vcpkg packages are installed to `out/vcpkg_installed/`.

## Building CMake+

CMake+ bootstraps with CMake (stage B0) and has no dependencies besides a C++23 compiler:
MSVC 19.40+ (Visual Studio 2022 17.10+), GCC 14+, or Clang 18+ with libc++.

```console
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release
```

On Linux and macOS: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build`.
The build produces `cmakeplus` and `ninja` side by side in `build/bin/`.

Try it on the example: `build/bin/Release/cmakeplus -C examples/skeleton build`.

CMake+ also builds itself from the `cmakeplus.toml` in the repository root (stage B2):

```console
build/bin/cmakeplus build -c release   # out/release/bin/cmakeplus
build/bin/cmakeplus test -c release    # the unit tests
```

`ctest -L slow` runs the self-hosting check: the CMake-built binary builds CMake+ (stage 2),
stage 2 rebuilds it (stage 3), both pass the unit tests, and the two binaries must be
bitwise identical.

Release packages: `python3 tools/package.py --build build [--config Release] --out dist` installs
the build into a zip (`cmakeplus-<version>-<os>-<arch>.zip`: `bin/cmakeplus`, `bin/ninja`,
licenses) with a `.sha256`, and for Windows also writes the scoop manifest and the winget
manifests. Pushing a `v*` tag runs `.github/workflows/release.yml`, which attaches them to a
draft GitHub release.

## Repository layout

| Path | Content |
|---|---|
| `src/<module>/` | One static library per module (`diag`, `platform`, `fp`, `manifest`, `toolchain`, `model`, `graph`, `exec`, `export`, `cli`). Layering rules: `tools/layers.toml`, checked by `tools/check_layering.py`. |
| `third_party/` | Vendored, pinned dependencies: toml++, BLAKE3, Catch2, Ninja |
| `tests/unit/` | Catch2 tests, one executable per module |
| `tests/manifest/format-1/` | Manifest conformance corpus with golden diagnostics |
| `tests/integration/` | End-to-end tests driving the `cmakeplus` binary |
| `examples/` | Example projects |
| `docs/assessment/` | The design: architecture, plan and open questions |
| `docs/design/` | Architecture decision records (ADRs) |

## License

Apache-2.0 (see [LICENSE](LICENSE)). Vendored code keeps its own license in
`third_party/*/`.
