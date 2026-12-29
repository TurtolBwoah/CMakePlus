# Move from CMake

In the folder of the CMake project:

```console
> wind import
running CMake (this also gets what the project downloads)
making the files that the CMake build generates
wrote windhover.toml: 12 targets; now run `wind build`
> wind build
```

Your CMake files stay as they are, so both builds keep working. Windhover needs CMake for this step only.

## Check the comments in the file

Most of the project carries over by itself. Two kinds of comments say what is different:

- `# TODO:` something is missing until you add it, such as flags for single source files or tests that
  CMake judges by their output. `wind import` says how many there are.
- `# Note:` it works as it is, but is good to know.

## What is in the file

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
  without `-g`. (Windhover's own release default has line numbers for stack traces and profilers.)
- `[[target.X.when]] cfg = 'config = "..."'` blocks for `$<CONFIG:...>` values.

## How it runs CMake

Windhover runs CMake in a folder of its own, `.windhover-import`, with the first of these that it finds:

1. The settings of a build folder that the project already has, such as `build/` or
   `cmake-build-debug/`. The newest one counts.
2. A preset from `CMakePresets.json`: the one named `default`, or else the first that works on this system.
3. CMake's defaults, with the compiler that Windhover uses (on Windows also outside a developer prompt), and vcpkg if the project has a `vcpkg.json`.

It then makes the sources and headers that the CMake build generates, compiling only the programs that generate
them. In a Visual Studio build folder that needs a build of the whole project, so it only happens there when
generated files are missing.

## Choosing the CMake options yourself

Put them after `--custom`. Windhover then uses no preset, and no settings from another build folder:

```console
> wind import --custom -DUSE_SSL=ON -DBUILD_TESTS=OFF
> wind import --custom --preset linux-release
```

You can also configure the project yourself and name the build folder:

```console
> cmake -S . -B build -G "Ninja Multi-Config" -DUSE_SSL=ON
> wind import build
```

A build folder with several configurations (Ninja Multi-Config, Visual Studio) is best, because it shows which
settings belong to debug or release.

## If CMake fails

Windhover shows CMake's error. If it can tell, it also says what to run: `git submodule update` when submodules are
missing, or `wind import --custom` with the project's options for leaving out its tests and examples.

## Good to know

- **Generated files** are used from `.windhover-import`, which Git ignores. On another computer,
  the command in the file's note about them makes the folder again without changing `windhover.toml`. The folder is no longer needed once
  [`generate`](manifest-steps.md#generated-sources-targetnamegenerate) and `configure` steps replace the files.
- **Compiler options** that a project picks per compiler are the ones for the compiler CMake used. If you name a
  build folder, use its compiler for Windhover too (`WINDHOVER_TOOLCHAIN=gcc wind build`).
- **Platform conditions** such as `if(WIN32)` are resolved for the system you import on.
- **A `CMakeLists.txt` in `build/cmake` or `cmake`** is found from the project's top folder. If it is somewhere else,
  give the folder above all sources with `-o`: `wind import other/cmake -o windhover.toml`.
- **Working folders of tests**: CTest runs a test in its build folder, Windhover in the manifest's folder. If a test does not
  find its files, set `test.working_dir`.
- **GoogleTest and Catch2 cases** that CTest finds with `gtest_discover_tests` or `catch_discover_tests` become
  one test with `test.parallel_cases = true`, so its cases still use all cores.

## Next

- [CMake to Windhover, side by side](cmake-reference.md): what to write instead of a CMake command, and what Windhover can't do yet.
- `examples/gargantuan` in the repository is a whole project that moved: a game engine with SDL, Luau and other
  libraries built from source.
