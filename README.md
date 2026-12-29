# Kestrel

Kestrel is a build system for C and C++. You describe the project in a `kestrel.toml` and run `kestrel build`. There is
no separate configure step.

It runs on Windows, Linux and macOS with MSVC, GCC or Clang, and gets packages from vcpkg.

<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-windows-dark.png">
    <img width="380" alt="Bar chart: build times of abseil, protobuf and Apache Arrow on Windows with Kestrel, CMake and Meson" src="https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-windows-light.png">
  </picture>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-linux-dark.png">
    <img width="380" alt="Bar chart: build times of abseil, protobuf and Apache Arrow on Linux with Kestrel, CMake and Meson" src="https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-linux-light.png">
  </picture>
</p>

*Full debug builds, all three tools with the same compiler. The charts come from the last run of the
[benchmarks workflow](https://github.com/TurtolBwoah/Kestrel/actions/workflows/benchmarks.yml).
[Release builds, small edits and Kestrel's own Clang](https://turtolbwoah.github.io/Kestrel/benchmarks/) are on the website.*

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
kestrel build               # writes out/debug/bin/hello
kestrel build -c release
kestrel test                # builds and runs the test targets
```

## Why is it faster?

A C++ compiler spends much of its time reading the same headers again for every source file. Precompiled headers fix that,
but in most build systems you have to write one and keep it up to date. Kestrel looks at what your files include and makes
them for you:

```toml
[defaults]
std_pch = true      # standard library headers
project_pch = true  # headers of your own that many files include
```

These are off in a new project, since they can clash with some code. The benchmarks use them.

Kestrel also compares what the compiler sees, not only when a file was saved, so editing a comment usually
compiles nothing. It has a [build cache](docs/guide/caching.md) that you can share with your team.

It can't do much about code that is slow to compile by itself. Apache Arrow is full of heavy templates, and
an optimized build of it is only a little faster than with CMake.

## Install

There are no downloads yet, so you build it yourself. You need CMake and Visual Studio 2022, GCC 14 or Clang 18, or newer.

```console
git clone https://github.com/TurtolBwoah/Kestrel
cd Kestrel
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

Put `build/bin` on your `PATH` (`build\bin\Release` with Visual Studio), then run `kestrel doctor` in a project to see which
compiler it found.

## Trying it on a CMake project

Run this in the project's folder. Kestrel runs CMake once to see how the project is built, and writes a
`kestrel.toml` for it. Your CMake files stay as they are.

```console
kestrel import
kestrel build
```

If the project needs its own CMake options, use `kestrel import --custom -DUSE_SSL=ON`. A few things don't carry
over. They are marked `TODO` in the file, and the [migration guide](docs/guide/migrating-from-cmake.md) says what to do with them.

## Documentation

The docs are at [turtolbwoah.github.io/Kestrel](https://turtolbwoah.github.io/Kestrel/). Good places to start:

- [Getting started](docs/guide/index.md)
- [`kestrel.toml` reference](docs/guide/manifest.md)
- [Making builds faster](docs/guide/faster-builds.md)

## Status

Kestrel is at version 0.0.x. It builds real projects, and every change is tested on Windows, Linux and macOS, but settings may
still change between versions. If you used it as CMake+, its name until December 2026, your
[old project files still work](docs/guide/index.md#coming-from-cmake).

Found a bug, or a project it can't build? Please [open an issue](https://github.com/TurtolBwoah/Kestrel/issues).
To work on Kestrel itself, see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

[Apache 2.0](LICENSE). Kestrel is not affiliated with Kitware, the makers of CMake.
