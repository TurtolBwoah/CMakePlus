# Kestrel

**A simple, fast C++ build system for Windows, Linux and macOS, with vcpkg. Builds for Android, iOS, WebAssembly and more.**

!!! note "Independent project"
    Kestrel is an independent project. It is not affiliated with or endorsed by Kitware, Inc. "CMake" is a trademark of Kitware.

Kestrel replaces the `CMakeLists.txt` + configure step with one declarative file, `kestrel.toml`:

```toml
format = 1

[project]
name = "hello"

[dependencies]
fmt = "11"

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
packages = ["fmt"]
```

## Goals

- **Simple.** A declarative TOML manifest, an optional [script](guide/scripting.md) for projects that need functions and loops, and usage requirements (public/private) like modern CMake.
- **A lot faster than CMake where it counts.** Near-instant configure, fast-by-default build settings, skipping work whose output did not change, and a team cache ([speed strategy](assessment/18-speed-strategy.md)).
- **Correct first.** A skipped rebuild or a cache hit that could be wrong is a bug, not an optimization. A rebuild oracle tests this continuously.
- **vcpkg-first.** It drives vcpkg, derives triplets, and uses packages without you writing `find_package`.

## Status

Early software (v0.0.x) that builds real projects on Windows, Linux and macOS. The [user guide](guide/index.md) shows how to use it, and the [README](https://github.com/TurtolBwoah/CMakePlus#benchmarks) has the benchmarks.

## Where to start reading

| If you want… | Read |
|---|---|
| The verdict and the key decisions | [Executive assessment](assessment/01-executive-assessment.md) |
| How it gets faster than CMake | [Speed strategy](assessment/18-speed-strategy.md) |
| The manifest format | [Configuration format](assessment/10-configuration-format.md) |
| The plan | [Roadmap](assessment/12-roadmap.md) |
