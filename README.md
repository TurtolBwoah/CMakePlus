# Kestrel

**A very fast C++ build system for Windows, Linux and macOS.**

The kestrel is a small, fast falcon. This one makes debug builds of real C++ projects **1.7 to 3.3 times as fast as CMake**
with the same Visual Studio compiler, and **3.5 to 5 times as fast** on Linux with its own tuned Clang.
You describe your project in one short file, and there is no configure step.

## Benchmarks

Full debug builds from an empty folder, in seconds. Lower is better.

| Windows, MSVC | CMake | Meson | Kestrel |
|---|---:|---:|---:|
| abseil | 53.9 | 57.5 | **17.2** |
| protobuf | 90.1 | 89.9 | **27.4** |
| Apache Arrow | 176.0 | 185.5 | **105.3** |

| Linux, GCC | CMake | Meson | Kestrel | Kestrel with its own Clang |
|---|---:|---:|---:|---:|
| abseil | 23.9 | 21.1 | **12.1** | **4.8** |
| protobuf | 49.6 | 52.4 | **24.7** | **10.5** |
| Apache Arrow | 249.5 | 254.1 | **193.1** | **72.3** |

A rebuild with nothing changed takes 0.02 seconds or less. After a change to one source file, the Windows builds
above take 0.2 to 2.3 seconds, against 0.8 to 2.7 with CMake.

Measured on GitHub's 4-core machines on 2026-12-27, with projects imported by `kestrel import cmake`. Release builds gain less when the compiler is the same:
[all results and how to repeat them](bench/README.md#cmake-meson-and-kestrel-2026-12-27).

## Why it is fast

- **Shared headers are read once.** Kestrel can precompile the headers that many files include, and picks them itself.
  Two settings in the quick start turn this on, and `kestrel import cmake` writes them for you.
- **Needless work is skipped.** Changing a comment usually recompiles nothing, and the same compile never runs twice.
- **Finished work is reused.** A built-in cache, local or shared with your team, brings back earlier builds.
- **It comes with a tuned Clang**, which it offers to install for you.

## Features

- One readable `kestrel.toml`, or a small [scripting language](docs/guide/scripting.md) when you need more
- [vcpkg packages](docs/guide/dependencies.md) without writing any CMake
- Imports existing CMake projects
- C++20 modules and `import std`
- Parallel test runner
- Builds for [Android, iOS, WebAssembly and more](docs/guide/platforms.md)
- Works with MSVC, Clang, GCC, Visual Studio, VS Code and clangd

## Install

There is no ready-made download yet, so build it from source. You need CMake and a C++23 compiler: Visual Studio 2022,
GCC 14 or Clang 18, or newer.

```console
git clone https://github.com/TurtolBwoah/CMakePlus kestrel
cd kestrel
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

Then add the folder with the new `kestrel` program to your `PATH`: `build/bin/Release` on Windows with Visual Studio,
`build/bin` elsewhere.

## Quick start

Put this in `kestrel.toml`, next to a `src` folder with your code:

```toml
format = 1

[project]
name = "hello"

[defaults]
std_pch = true      # precompile the standard headers
project_pch = true  # and your own that many files include

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
```

```console
kestrel build
```

The program is now in `out/debug/bin`. For a fast release build, use `kestrel build -c release`.

**Coming from CMake?** Configure your project once, then let Kestrel write the file for you:

```console
kestrel import cmake build
kestrel build
```

## Documentation

- [User guide](docs/guide/index.md)
- [All commands](docs/guide/commands.md)
- [All settings](docs/guide/manifest.md)
- [Moving from CMake](docs/guide/migrating-from-cmake.md)
- [Faster builds](docs/guide/faster-builds.md)

## Status

Kestrel is early software (0.0.x). It is tested on Windows, Linux and macOS, but settings can still change.
It was called CMake+ until December 2026, and [old projects still build](docs/guide/index.md#coming-from-cmake).

## Contributing

Bug reports and pull requests are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) explains how to build and test Kestrel.

## License

[Apache 2.0](LICENSE). The code in `third_party` keeps its own licenses.

Kestrel is an independent project, not affiliated with or endorsed by Kitware, Inc. "CMake" is a trademark of Kitware.
