# Migrating from CMake

## Start with `cmakeplus import cmake`

CMake+ can draft a `cmakeplus.toml` from a CMake build folder that has been configured. It
reads CMake's File API, so it sees the targets as CMake resolved them, after every
`if()` and function call.

```console
> cmake -S . -B build -G Ninja             # any generator; a multi-config one is best
> cmake --build build                      # only if CMake generates sources or headers
> cmakeplus import cmake build
wrote cmakeplus.toml: 12 targets, 3 TODOs
> cmakeplus build
```

The draft has:

- one `[target.X]` per executable, static library and shared library, with sources as
  globs where a glob lists exactly the same files;
- include folders, defines and compile options (also those the project adds with
  `add_definitions` or to `CMAKE_CXX_FLAGS`), split into `public` and `private` by looking
  at what dependents inherited;
- dependencies between targets (only the direct ones);
- tests from `add_test`, with their arguments, labels, timeouts and working folders;
- vcpkg packages, when the build used vcpkg's toolchain file, as `packages = [...]` and
  `[dependencies]`. Packages that came from elsewhere, such as the system, are listed as
  commented-out `[dependencies]` lines with the vcpkg port they probably match;
- the optimization level of each optimized configuration, and `debug_info = "none"` where CMake built
  without `-g`. (CMake+'s own release default has line numbers for stack traces and profilers.)
  Release settings come from CMake's cache when the build folder has no Release configuration;
- `[[target.X.when]] cfg = 'config = "..."'` blocks for `$<CONFIG:...>` values, when the
  build folder is multi-config.

What it cannot carry over is marked with a `# TODO` comment: custom commands and targets,
`configure_file`, per-source flags, INTERFACE libraries, precompiled headers, and
platform conditions (the File API only shows the platform you configured on). Search the
draft for `TODO`, fix each one, and delete the comment.

Five things to know:

- Options that a project picks per compiler are the ones for the compiler CMake used. Use the
  same one for CMake+ (`CMAKEPLUS_TOOLCHAIN=gcc cmakeplus build` after a GCC configure), or
  configure CMake with Clang before you import, if you build with CMake+ Clang.
- Sources and headers that CMake generated are used from the CMake build folder, so the draft
  builds right away. Keep that folder until a `[[target.X.generate]]` step replaces it.
- When `CMakeLists.txt` lies below the sources (`build/cmake/CMakeLists.txt`), put the manifest
  in the folder above them all: `cmakeplus import cmake build -o ../../cmakeplus.toml`.
- CTest runs a test in its build folder, CMake+ in the manifest's folder. If a test does not
  find its files, set `test.working_dir`. Tests that CMake judged by their output
  (`PASS_REGULAR_EXPRESSION`) or expected to fail (`WILL_FAIL`) are left out, with a TODO.
- A program whose cases CTest finds with `gtest_discover_tests` or `catch_discover_tests` becomes
  one test with `test.parallel_cases = true`, so its cases still use all cores.

## How CMake concepts map

| CMake | CMake+ |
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
| `CMAKE_BUILD_TYPE` / `--config Release` | `cmakeplus build -c release` |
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
| `ctest -L fast -j8` | `cmakeplus test -l fast -j 8` |

## What is different on purpose

- **No configure step.** `cmakeplus build` reads the manifest every time it changes. There is
  no `CMakeCache.txt` to get out of date and no build folder to delete when things go wrong.
- **Settings first, a language when you need one.** `cmakeplus.toml` has no variables, functions or
  loops; its conditions are `[[when]]` blocks on platform, architecture, configuration and
  compiler. A [`cmakeplus.build` script](scripting.md) has all of them; its page lists
  [what replaces what](scripting.md#coming-from-cmake). Logic that generates files belongs in a
  program run by a generate step.
- **One build folder, every configuration.** Outputs go to `out/<config>/`; switching
  configurations does not rebuild the others.
- **Paths are relative to the manifest** and globs are re-expanded on every build, so adding
  a file is enough.
- **Strict C++ with MSVC.** CMake+ passes `/permissive-`, which CMake does not. It makes `cl` about 10% slower with
  precompiled headers and 25% without, so `import cmake` writes `conformance = "clang-cl"`: only clang-cl, which is
  faster with it, still gets it.
- **Errors carry codes.** `cmakeplus explain <code>` explains each one.

## Things CMake+ does not do (yet)

- Install rules and packaging (`install()`, CPack), and exporting targets for other CMake
  projects.
- Languages other than C and C++, such as CUDA, Fortran or assembly files.
- C++20 header units (`import <vector>;`). [Modules](faster-builds.md#c20-modules) and
  [`import std`](faster-builds.md#import-std) work.
- macOS and cross-compiling.

If your build depends on one of these, keep CMake for that part for now.

`examples/gargantuan` in the CMake+ repository is a complete migration: a game engine with
SDL, Luau and other libraries built from source.
