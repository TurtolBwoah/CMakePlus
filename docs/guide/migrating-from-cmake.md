# Migrating from CMake

## Start with `kestrel import`

In the folder of the CMake project:

```console
> kestrel import
running CMake (this also gets what the project downloads)
making the files that the CMake build generates
wrote kestrel.toml: 12 targets; now run `kestrel build`
> kestrel build
```

Your CMake files stay as they are, so both builds keep working. Kestrel needs CMake for this step only.

### What it chooses for you

Kestrel runs CMake in a folder of its own, `.kestrel-import`, with the first of these that it finds:

1. The settings of a build folder that the project already has, such as `build/` or
   `cmake-build-debug/`. The newest one counts.
2. A preset from `CMakePresets.json`: the one named `default`, or else the first that works on this system.
3. CMake's defaults, with the compiler that Kestrel uses (on Windows also outside a developer prompt), and vcpkg if the project has a `vcpkg.json`.

It then makes the sources and headers that the CMake build generates, compiling only the programs that generate
them. In a Visual Studio build folder that needs a build of the whole project, so it only happens there when
generated files are missing.

### Choosing the CMake options yourself

Put them after `--custom`. Kestrel then uses no preset, and no settings from another build folder:

```console
> kestrel import --custom -DUSE_SSL=ON -DBUILD_TESTS=OFF
> kestrel import --custom --preset linux-release
```

You can also configure the project yourself and name the build folder:

```console
> cmake -S . -B build -G "Ninja Multi-Config" -DUSE_SSL=ON
> kestrel import build
```

A build folder with several configurations (Ninja Multi-Config, Visual Studio) is best, because it shows which
settings belong to debug or release.

### If CMake fails

Kestrel shows CMake's error. If it can tell, it also says what to run: `git submodule update` when submodules are
missing, or `kestrel import --custom` with the project's options for leaving out its tests and examples.

### What is in the file

- One `[target.X]` per program and library, with sources as globs where a glob lists exactly the same files.
- Include folders, defines and compile options (also those the project adds with
  `add_definitions` or to `CMAKE_CXX_FLAGS`), split into `public` and `private` by looking
  at what dependents inherited.
- Dependencies between targets (only the direct ones).
- Tests from `add_test`, with their arguments, labels, timeouts and working folders.
- Precompiled headers from `target_precompile_headers`.
- Libraries that CMake downloads with `FetchContent`, as targets of their own.
- vcpkg packages, when the build used vcpkg's toolchain file, as `packages = [...]` and
  `[dependencies]`. Packages that came from elsewhere, such as the system, are listed as
  commented-out `[dependencies]` lines with the vcpkg port they probably match.
- The optimization level of each optimized configuration, and `debug_info = "none"` where CMake built
  without `-g`. (Kestrel's own release default has line numbers for stack traces and profilers.)
- `[[target.X.when]] cfg = 'config = "..."'` blocks for `$<CONFIG:...>` values.

Two kinds of comments say what is different:

- `# TODO:` something is missing until you add it, such as flags for single source files or tests that
  CMake judges by their output. `kestrel import` says how many there are.
- `# Note:` it works as it is, but is good to know.

### Good to know

- **Generated files** are used from `.kestrel-import`, which Git ignores. On another computer,
  the command in the file's note about them makes the folder again without changing `kestrel.toml`. The folder is no longer needed once
  [`generate`](manifest-targets.md#generated-sources-targetnamegenerate) and `configure` steps replace the files.
- **Compiler options** that a project picks per compiler are the ones for the compiler CMake used. If you name a
  build folder, use its compiler for Kestrel too (`KESTREL_TOOLCHAIN=gcc kestrel build`).
- **Platform conditions** such as `if(WIN32)` are resolved for the system you import on.
- **A `CMakeLists.txt` in `build/cmake` or `cmake`** is found from the project's top folder. If it is somewhere else,
  give the folder above all sources with `-o`: `kestrel import other/cmake -o kestrel.toml`.
- **Working folders of tests**: CTest runs a test in its build folder, Kestrel in the manifest's folder. If a test does not
  find its files, set `test.working_dir`.
- **GoogleTest and Catch2 cases** that CTest finds with `gtest_discover_tests` or `catch_discover_tests` become
  one test with `test.parallel_cases = true`, so its cases still use all cores.

## How CMake concepts map

| CMake | Kestrel |
|---|---|
| `project(app CXX)` + `set(CMAKE_CXX_STANDARD 20)` | `[project] name = "app"`, `cxx_std = "c++20"` |
| `-DCMAKE_TOOLCHAIN_FILE=...`, `CMAKE_SYSTEM_NAME` | [`--platform <name>`](platforms.md) or `[platform.<name>]` |
| `add_executable(app ...)` | `[target.app] type = "executable"` |
| `add_library(core STATIC ...)` | `type = "static"` |
| `add_library(core SHARED ...)` | `type = "shared"` |
| `add_library(parts OBJECT ...)` | `type = "object"`; its objects go into the targets that list it in `deps` or `public_deps` |
| `add_library(hdr INTERFACE)` | A target without `sources`; its `public` settings reach dependents |
| `add_executable` + `add_test` | `type = "test"`, with `[target.X.test]` for arguments |
| `target_sources` / `file(GLOB ...)` | `sources = ["src/**/*.cpp"]`; new files are picked up without re-running anything |
| `target_include_directories(t PUBLIC inc)` | `public.includes = ["inc"]` |
| `target_compile_definitions(t PRIVATE X)` | `defines = ["X"]` |
| `target_compile_options` | `compile_options` |
| `target_link_libraries(t PRIVATE core)` | `deps = ["core"]` |
| `target_link_libraries(t PUBLIC core)` | `public_deps = ["core"]` |
| `target_link_libraries(t PRIVATE user32)` | `link_libraries = ["user32.lib"]` |
| `target_link_options` | `link_options` |
| `find_package(fmt CONFIG REQUIRED)` + `fmt::fmt` | `[dependencies] fmt = "*"` and `packages = ["fmt"]` |
| `CMAKE_BUILD_TYPE` / `--config Release` | `kestrel build -c release` |
| Custom build type | `[configs.profile] inherits = "release"` |
| `if(WIN32)` around target settings | `[[target.X.when]] cfg = "windows"` |
| `$<CONFIG:Debug>` | `[[target.X.when]] cfg = 'config = "debug"'` |
| `$<CXX_COMPILER_ID:MSVC>` | `[[target.X.when]] cfg = 'toolchain = "msvc"'` |
| `add_subdirectory(libs/core)` | `[workspace] members = ["libs/core"]`, one manifest per folder |
| `add_custom_command(OUTPUT gen.h ...)` | `[[target.X.generate]]` with `outputs = ["gen.h"]` |
| `foreach(f ...)` around `add_custom_command` | `[[target.X.generate]]` with `for_each = ["shaders/*.vert"]` |
| `add_custom_command(TARGET X POST_BUILD ... copy)` of generated files | `runtime_dir = "shaders"` in the generate step |
| `configure_file(config.h.in config.h)` | `[[target.X.configure]]` with `template` and `output` |
| `check_include_file`, `check_function_exists` | `check_headers` and `check_functions` of the configure step |
| `pkg_check_modules(X11 x11)` | `[dependencies] x11 = { pkg_config = ["x11"] }` |
| `target_precompile_headers` | `pch = "src/pch.h"` |
| `CMAKE_UNITY_BUILD` | `[configs.X] unity = { enabled = true }` |
| `CMAKE_CXX_COMPILER_LAUNCHER=sccache` | `[cache] backend = "sccache"` |
| `CMAKE_EXPORT_COMPILE_COMMANDS` | Always on: `compile_commands.json` at the project root |
| `set_target_properties(t PROPERTIES OUTPUT_NAME x)` | `output_name = "x"` |
| `WIN32_EXECUTABLE` | `subsystem = "windows"` |
| `CMAKE_MSVC_RUNTIME_LIBRARY` | `[configs.X] runtime = "static"` |
| `ctest -L fast -j8` | `kestrel test -l fast -j 8` |

## What is different on purpose

- **No configure step.** `kestrel build` reads the manifest every time it changes. There is
  no `CMakeCache.txt` to get out of date and no build folder to delete when things go wrong.
- **Settings first, a language when you need one.** `kestrel.toml` has no variables, functions or
  loops; its conditions are `[[when]]` blocks on platform, architecture, configuration and
  compiler. A [`kestrel.build` script](scripting.md) has all of them; its page lists
  [what replaces what](scripting.md#coming-from-cmake). Logic that generates files belongs in a
  program run by a generate step.
- **One build folder, every configuration.** Outputs go to `out/<config>/`; switching
  configurations does not rebuild the others.
- **Paths are relative to the manifest** and globs are re-expanded on every build, so adding
  a file is enough.
- **Strict C++ with MSVC.** Kestrel passes `/permissive-`, which CMake does not. It makes `cl` about 10% slower with
  precompiled headers and 25% without, so `kestrel import` writes `conformance = "clang-cl"`: only clang-cl, which is
  faster with it, still gets it.
- **Errors carry codes.** `kestrel explain <code>` explains each one.

## Things Kestrel does not do (yet)

- Install rules and packaging (`install()`, CPack), and exporting targets for other CMake
  projects.
- Languages other than C and C++, such as CUDA, Fortran or assembly files.
- C++20 header units (`import <vector>;`). [Modules](modules.md#c20-modules) and
  [`import std`](modules.md#import-std) work.
- macOS and cross-compiling.

If your build depends on one of these, keep CMake for that part for now.

`examples/gargantuan` in the Kestrel repository is a complete migration: a game engine with
SDL, Luau and other libraries built from source.
