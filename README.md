<img src="website/public/static/logo.svg" width="96" alt="Windhover logo: a falcon's head made of two arrows">

# Windhover

Windhover is a build system for C and C++. You describe the project in a `windhover.toml` and run `wind build`. There is
no separate configure step.

It runs on Windows, Linux and macOS with MSVC, GCC or Clang, and gets packages from vcpkg, Conan or NuGet.

<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/TurtolBwoah/Windhover/benchmark-results/chart-windows-dark.png">
    <img width="380" alt="Bar chart: build times of abseil, protobuf and Apache Arrow on Windows with Windhover, CMake and Meson" src="https://raw.githubusercontent.com/TurtolBwoah/Windhover/benchmark-results/chart-windows-light.png">
  </picture>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/TurtolBwoah/Windhover/benchmark-results/chart-linux-dark.png">
    <img width="380" alt="Bar chart: build times of abseil, protobuf and Apache Arrow on Linux with Windhover, CMake and Meson" src="https://raw.githubusercontent.com/TurtolBwoah/Windhover/benchmark-results/chart-linux-light.png">
  </picture>
</p>

*Full debug builds, all three tools with the same compiler. The charts come from the last run of the
[benchmarks workflow](https://github.com/TurtolBwoah/Windhover/actions/workflows/benchmarks.yml).
[Release builds, small edits and Windhover's own Clang](https://turtolbwoah.github.io/Windhover/benchmarks/) are on the website.*

## Example

```toml
format = 1

[project]
name = "hello"
cxx_std = "c++20"

[dependencies]
fmt = "*"

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
packages = ["fmt"]
```

```console
wind new hello           # starts a project in a new folder
wind run                 # builds it and starts it
wind add fmt             # adds a library
wind build -c release    # writes out/release/bin/hello
wind test                # builds and runs the test targets
```

## Why is it faster?

A C++ compiler spends much of its time reading the same headers again for every source file. Precompiled headers fix that,
but in most build systems you have to write one and keep it up to date. Windhover looks at what your files include and makes
them for you:

```toml
[defaults]
std_pch = true      # standard library headers
project_pch = true  # headers of your own that many files include
```

These are off in a new project, since they can clash with some code. The benchmarks use them.

Windhover also compares what the compiler sees, not only when a file was saved, so editing a comment usually
compiles nothing. It has a [build cache](docs/guide/caching.md) that you can share with your team.

It can't do much about code that is slow to compile by itself. Apache Arrow is full of heavy templates, and
an optimized build of it is only a little faster than with CMake.

## Install

On Linux and Intel Macs (Apple Silicon has no download yet, so build it yourself there):

```console
curl -fsSL https://turtolbwoah.github.io/Windhover/install.sh | sh
```

On Windows, in PowerShell:

```console
irm https://turtolbwoah.github.io/Windhover/install.ps1 | iex
```

Or with [Scoop](https://scoop.sh):

```console
scoop install https://raw.githubusercontent.com/TurtolBwoah/Windhover/main/bucket/windhover.json
```

Then open a new terminal and run `wind doctor` to see which compiler it found. Run the same command again to
update, or `scoop update windhover` with Scoop. You still need a C++ compiler: Visual Studio 2022, GCC 14 or Clang 18, or newer.

<details>
<summary>Build it yourself instead</summary>

You need CMake and one of the compilers above.

```console
git clone https://github.com/TurtolBwoah/Windhover
cd Windhover
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

Put `build/bin` on your `PATH` (`build\bin\Release` with Visual Studio).

</details>

## Trying it on a CMake project

Run this in the project's folder. Windhover runs CMake once to see how the project is built, and writes a
`windhover.toml` for it. Your CMake files stay as they are.

```console
wind import
wind build
```

If the project needs its own CMake options, use `wind import --custom -DUSE_SSL=ON`. A few things don't carry
over. They are marked `TODO` in the file, and the [migration guide](docs/guide/migrating-from-cmake.md) says what to do with them.

## Documentation

The docs are at [turtolbwoah.github.io/Windhover/docs](https://turtolbwoah.github.io/Windhover/docs/). Good places to start:

- [Getting started](docs/guide/index.md)
- [`windhover.toml` reference](docs/guide/manifest.md)
- [Making builds faster](docs/guide/faster-builds.md)

## Status

[![Current version](https://img.shields.io/github/v/release/TurtolBwoah/Windhover?filter=v*&label=version)](https://github.com/TurtolBwoah/Windhover/releases)

Windhover builds real projects, and every change is tested on Windows, Linux and macOS, but settings may
still change between versions. If you used it as Kestrel or CMake+, its names until December 2026, your
[old project files still work](docs/guide/older-names.md).

Found a bug, or a project it can't build? Please [open an issue](https://github.com/TurtolBwoah/Windhover/issues).
To work on Windhover itself, see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

[Apache 2.0](LICENSE). Windhover is not affiliated with Kitware, the makers of CMake.
