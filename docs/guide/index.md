# Kestrel user guide

Kestrel builds C and C++ projects from one declarative file, `kestrel.toml`. There is no
configure step: you list targets, their sources and their dependencies, and `kestrel build`
does the rest. Projects that need functions, loops or options can use a
[script](scripting.md) instead. It is built for Windows with MSVC and
vcpkg first, also runs on Linux and macOS, and builds for [Android, iOS, WebAssembly and more](platforms.md).

| Page | What it covers |
|---|---|
| [Getting started](#getting-started) (below) | Install, a first project, build, run, test |
| [Manifest reference](manifest.md) | Every key of `kestrel.toml` |
| [Build scripts](scripting.md) | `kestrel.build`: variables, functions, loops, conditions and options |
| [Commands](commands.md) | Every `kestrel` command, its options, exit codes and environment variables |
| [Dependencies with vcpkg](dependencies.md) | Using vcpkg packages and prebuilt libraries |
| [Build caching](caching.md) | sccache, ccache, Kestrel's own cache and a shared team cache |
| [Faster builds](faster-builds.md) | Precompiled headers, unity builds, `import std`, and finding where time goes |
| [Migrating from CMake](migrating-from-cmake.md) | `kestrel import cmake` and how CMake concepts map |

When something goes wrong, every error has a code such as `E0101`.
`kestrel explain E0101` says what it means and how to fix it.

## Getting started

### Install

Download the zip for your platform from the project's releases, unpack it anywhere and put
its `bin` folder on `PATH`. It holds `kestrel` and the `ninja` it runs. To build Kestrel
from source instead, see the [README](https://github.com/TurtolBwoah/CMakePlus#building-kestrel).

Check what it found:

```console
> kestrel doctor
```

On Windows, Kestrel finds Visual Studio 2022 (or its Build Tools) through `vswhere`, so you
don't need a developer command prompt. On Linux it uses `g++` or `clang++` from `PATH`, and on macOS the compiler of Xcode or its
command line tools.

### Coming from CMake+

Kestrel was called CMake+ until December 2026. Projects from then build without changes:

- `cmakeplus.toml` and `cmakeplus.build` are read in every folder that has no file with the new
  name (`kestrel.toml`, `kestrel.build`). The settings `backend = "cmakeplus"` and
  `prefer = ["cmakeplus-clang"]` mean `"kestrel"` and `"kestrel-clang"`.
- Environment variables that begin with `CMAKEPLUS_` count where the `KESTREL_` one is not set.
- An installed CMake+ Clang is used as it is. The state folder `.cmakeplus` becomes `.kestrel`
  at the first build, which keeps the project's `-D` options.
- The command is now `kestrel`, so scripts and CI jobs that call `cmakeplus` need the new name.
  For Visual Studio, run `kestrel ide vs` again.
- The first build compiles everything again and fills a new cache. The old cache can go:
  `~/.cache/cmakeplus` on Linux and macOS, `%LOCALAPPDATA%\cmakeplus\cache` on Windows.

### A first project

Make a folder with two files:

```text
hello/
  kestrel.toml
  src/main.cpp
```

```toml
format = 1

[project]
name = "hello"
cxx_std = "c++20"

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
```

```cpp
// src/main.cpp
#include <cstdio>

int main() { std::puts("hello from Kestrel"); }
```

Build it from the `hello` folder:

```console
> kestrel build
building hello (debug) with MSVC 19.44.35207 (toolset 14.44.35207, Windows SDK 10.0.26100.0)
[1/2] CXX src/main.cpp
[2/2] LINK out/debug/bin/hello.exe
> out\debug\bin\hello.exe
hello from Kestrel
```

`kestrel` with no command is the same as `kestrel build`. A second build with nothing
changed does no work. `kestrel build -c release` builds the release configuration into
`out/release/`.

### Where things go

| Path | Content |
|---|---|
| `out/<config>/bin/` | Programs, tests and DLLs (`.so` files on Linux) |
| `out/<config>/lib/` | Static libraries and import libraries |
| `out/<config>/obj/<target>/` | Object files |
| `out/<config>/gen/<target>/` | Generated sources and headers |
| `out/vcpkg_installed/` | vcpkg packages |
| `.kestrel/` | Kestrel's own state; safe to delete (it also holds the [options](scripting.md#options) you set with `-D`) |
| `compile_commands.json` | Written at the project root for clangd and other tools |

Add `out/` and `.kestrel/` to `.gitignore`.

### A library and a test

Targets depend on each other with `deps`. A library's `public` settings reach every target
that depends on it:

```toml
format = 1

[project]
name = "calc"
cxx_std = "c++20"

[target.calc]
type = "static"
sources = ["lib/*.cpp"]
public.includes = ["include"]

[target.calc-cli]
type = "executable"
output_name = "calc"
sources = ["app/*.cpp"]
deps = ["calc"]

[target.calc-tests]
type = "test"
sources = ["tests/*.cpp"]
deps = ["calc"]
```

`kestrel build` builds all three. `kestrel test` builds the test targets and runs them
in parallel; a test passes when its program exits with 0.

```console
> kestrel test
running 1 test
[1/1] PASS    calc-tests (0.00s)

test result: ok. 1 passed, 0 failed (1 total) in 0.00s
```

### Editor support

- **clangd and VS Code:** clangd reads the `compile_commands.json` that every build writes.
- **Visual Studio:** `kestrel ide vs` writes "Open Folder" files. Open the folder in Visual
  Studio; Build runs kestrel and F5 debugs any program or test.
- **Completion in `kestrel.toml`:** put
  `#:schema https://raw.githubusercontent.com/TurtolBwoah/CMakePlus/main/schemas/kestrel-1.schema.json`
  on the first line. Editors with Taplo (Even Better TOML in VS Code) then complete and check
  every key.

### Next steps

- Add packages from vcpkg: [Dependencies](dependencies.md).
- Building for Android, iOS, WebAssembly and other systems: [platforms](platforms.md).
- Different settings per platform or configuration: [`[[target.X.when]]`](manifest.md#when-blocks).
- Several folders with their own manifests: [workspaces](manifest.md#workspace).
- Make builds faster: [caching](caching.md) and [faster builds](faster-builds.md).
