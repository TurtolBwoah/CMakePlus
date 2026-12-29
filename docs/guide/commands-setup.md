# Commands for projects and tools

Fetching packages, importing projects, editors and compilers.

## `fetch`

```text
wind fetch [-c <config>]
```

For `[cache] backend = "windhover"` with a `remote`. Looks up every cacheable step whose outputs
are missing or older than its sources and downloads the remote's results into the local cache,
many at a time, without building. The next build then finds them locally. `build` downloads
what it needs by itself, so `fetch` is for running ahead of time, for example from a git hook:

```sh
# .git/hooks/post-merge and .git/hooks/post-checkout
wind fetch >/dev/null 2>&1 &
```

## `add`

```text
wind add <library>... [--to <target>]
```

Adds [libraries from vcpkg](dependencies.md) to `windhover.toml` and installs them. `--to` names the target that uses
them, when there are several. It downloads vcpkg if there is none. `conan:<name>` and `nuget:<name>` take a library from
[Conan or NuGet](dependencies-conan-nuget.md).

## `deps`

```text
wind deps [show|install]
```

`show` (the default) lists what each package contributes: include folders, defines and
libraries. `install` installs them again even when nothing changed.

## `import`

```text
wind import [<folder>] [-o <file>] [--force] [--custom <CMake options>...]
```

Writes a `windhover.toml` for the CMake project in this folder, or in the folder you name. It runs
CMake with settings it chooses, or reads a CMake build folder if you name one. See
[Move from CMake](migrating-from-cmake.md).

| Option | Meaning |
|---|---|
| `--custom <CMake options>...` | Run CMake with these options, and choose none for you. It comes last: everything after it goes to CMake |
| `-o`, `--output <file>` | Where to write it (`-` for standard output; default: `windhover.toml` in the project's folder) |
| `--force` | Overwrite an existing file |

`wind import cmake` is the same command.

## `ide vs`

Writes Visual Studio "Open Folder" files (`.vs/tasks.vs.json`, `.vs/launch.vs.json`,
`CppProperties.json`): Build runs `wind build`, F5 debugs any program or test, and IntelliSense
gets the include folders and defines.

## `graph`

```text
wind graph [-c <config>] [--dot]
```

Prints the planned steps, or with `--dot` the target graph in Graphviz format
(`wind graph --dot | dot -Tsvg -o graph.svg`).

## `toolchain install`

```text
wind toolchain install [--force]
```

Downloads Windhover Clang, the tuned Clang that Windhover uses by default on Linux x64 and Windows x64, into
`~/.local/share/windhover/clang/<version>` on Linux or `%LOCALAPPDATA%\windhover\clang\<version>` on
Windows (or `WINDHOVER_CLANG_DIR`), after checking its SHA-256. It is upstream Clang built with
profile-guided optimization, ThinLTO and a faster memory allocator: the same compiler and the same output,
only faster. On Windows it is `clang-cl`, used with the MSVC headers, libraries and linker. `--force` reinstalls it.

When a build would use Windhover Clang and it is missing, `wind build` in a terminal offers to
install it, and asks once more ("are you sure?") before building without it. A "no" is remembered.
Scripts and CI fall back to the system compiler quietly; set `WINDHOVER_CLANG_AUTO_INSTALL=1` to
install it there. To opt out for a project, set `[toolchain] prefer`; for one shell, set
`WINDHOVER_TOOLCHAIN=gcc`.
