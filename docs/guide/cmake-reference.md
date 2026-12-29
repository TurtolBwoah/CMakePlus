# CMake to Windhover, side by side

Look up what you would write in CMake, and what to write in `windhover.toml` instead. To convert a whole project, start with
[`wind import`](migrating-from-cmake.md).

## How CMake concepts map

| CMake | Windhover |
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
| `CMAKE_BUILD_TYPE` / `--config Release` | `wind build -c release` |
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
| `ctest -L fast -j8` | `wind test -l fast -j 8` |

## What is different on purpose

- **No configure step.** `wind build` reads the manifest every time it changes. There is
  no `CMakeCache.txt` to get out of date and no build folder to delete when things go wrong.
- **Settings first, a language when you need one.** `windhover.toml` has no variables, functions or
  loops; its conditions are `[[when]]` blocks on platform, architecture, configuration and
  compiler. A [`windhover.build` script](scripting.md) has all of them; its page lists
  [what replaces what](scripting-reference.md#coming-from-cmake). Logic that generates files belongs in a
  program run by a generate step.
- **One build folder, every configuration.** Outputs go to `out/<config>/`; switching
  configurations does not rebuild the others.
- **Paths are relative to the manifest** and globs are re-expanded on every build, so adding
  a file is enough.
- **Strict C++ with MSVC.** Windhover passes `/permissive-`, which CMake does not. It makes `cl` about 10% slower with
  precompiled headers and 25% without, so `wind import` writes `conformance = "clang-cl"`: only clang-cl, which is
  faster with it, still gets it.
- **Errors carry codes.** `wind explain <code>` explains each one.

## Things Windhover does not do (yet)

- Install rules and packaging (`install()`, CPack), and exporting targets for other CMake
  projects.
- Languages other than C and C++, such as CUDA or Fortran.
- C++20 header units (`import <vector>;`). [Modules](modules.md#c20-modules) and
  [`import std`](modules.md#import-std) work.

If your build depends on one of these, keep CMake for that part for now.

`examples/gargantuan` in the Windhover repository is a complete migration: a game engine with
SDL, Luau and other libraries built from source.
