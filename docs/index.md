---
hide:
  - navigation
  - toc
---

# Windhover

Windhover is a build system for C and C++. You describe the project in a `windhover.toml` and run `wind build`.
There is no separate configure step. It runs on Windows, Linux and macOS, and gets packages from vcpkg.
{ .lead }

[Get started](guide/index.md){ .md-button .md-button--primary }
[Coming from CMake](guide/migrating-from-cmake.md){ .md-button }

## How fast is it?

<div class="charts" markdown>
![Build times on Windows with Windhover, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-windows-light.svg#only-light)
![Build times on Windows with Windhover, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-windows-dark.svg#only-dark)
![Build times on Linux with Windhover, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-linux-light.svg#only-light)
![Build times on Linux with Windhover, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-linux-dark.svg#only-dark)
</div>

Full debug builds, all three tools with the same compiler. The [benchmarks](benchmarks/index.md) also cover release
builds, small edits and Windhover's own Clang.

## A project file

```toml
format = 1

[project]
name = "hello"
cxx_std = "c++20"

[dependencies]
fmt = "*"                   # from vcpkg

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
packages = ["fmt"]
```

```console
> wind build
> wind test
```

## Find your way

| You want to | Read |
|---|---|
| Install Windhover and build a first project | [Getting started](guide/index.md) |
| Try it on a project that uses CMake | [Migrating from CMake](guide/migrating-from-cmake.md) |
| Use libraries from vcpkg | [Dependencies](guide/dependencies.md) |
| Cut build times further | [Faster builds](guide/faster-builds.md) |
| Share build results with your team or CI | [Build caching](guide/caching.md) |
| Build for Android, iOS or WebAssembly | [Other systems](guide/platforms.md) |
| Look up a setting or a command | [`windhover.toml`](guide/manifest.md), [commands](guide/commands.md) |

Windhover is at version 0.0.x: it builds real projects, but settings may still change.

Windhover is an independent project, not affiliated with or endorsed by Kitware, Inc. "CMake" is a trademark of Kitware.
{ .fine-print }
