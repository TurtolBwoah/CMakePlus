# Commands for projects and tools

Fetching packages, importing projects, editors and compilers.

## `fetch`

```text
kestrel fetch [-c <config>]
```

For `[cache] backend = "kestrel"` with a `remote`. Looks up every cacheable step whose outputs
are missing or older than its sources and downloads the remote's results into the local cache,
many at a time, without building. The next build then finds them locally. `build` downloads
what it needs by itself, so `fetch` is for running ahead of time, for example from a git hook:

```sh
# .git/hooks/post-merge and .git/hooks/post-checkout
kestrel fetch >/dev/null 2>&1 &
```

## `deps`

```text
kestrel deps [show|install]
```

`show` (the default) lists what each vcpkg package contributes: include folders, defines and
libraries. `install` runs `vcpkg install` even when nothing changed.

## `import`

```text
kestrel import [<folder>] [-o <file>] [--force] [--custom <CMake options>...]
```

Writes a `kestrel.toml` for the CMake project in this folder, or in the folder you name. It runs
CMake with settings it chooses, or reads a CMake build folder if you name one. See
[Migrating from CMake](migrating-from-cmake.md).

| Option | Meaning |
|---|---|
| `--custom <CMake options>...` | Run CMake with these options, and choose none for you. It comes last: everything after it goes to CMake |
| `-o`, `--output <file>` | Where to write it (`-` for standard output; default: `kestrel.toml` in the project's folder) |
| `--force` | Overwrite an existing file |

`kestrel import cmake` is the same command.

## `ide vs`

Writes Visual Studio "Open Folder" files (`.vs/tasks.vs.json`, `.vs/launch.vs.json`,
`CppProperties.json`): Build runs kestrel, F5 debugs any program or test, and IntelliSense
gets the include folders and defines.

## `graph`

```text
kestrel graph [-c <config>] [--dot]
```

Prints the planned steps, or with `--dot` the target graph in Graphviz format
(`kestrel graph --dot | dot -Tsvg -o graph.svg`).

## `toolchain install`

```text
kestrel toolchain install [--force]
```

Downloads Kestrel Clang, the tuned Clang that Kestrel uses by default on Linux x64 and Windows x64, into
`~/.local/share/kestrel/clang/<version>` on Linux or `%LOCALAPPDATA%\kestrel\clang\<version>` on
Windows (or `KESTREL_CLANG_DIR`), after checking its SHA-256. It is upstream Clang built with
profile-guided optimization, ThinLTO and a faster memory allocator: the same compiler and the same output,
only faster. On Windows it is `clang-cl`, used with the MSVC headers, libraries and linker. `--force` reinstalls it.

When a build would use Kestrel Clang and it is missing, `kestrel build` in a terminal offers to
install it, and asks once more ("are you sure?") before building without it. A "no" is remembered.
Scripts and CI fall back to the system compiler quietly; set `KESTREL_CLANG_AUTO_INSTALL=1` to
install it there. To opt out for a project, set `[toolchain] prefer`; for one shell, set
`KESTREL_TOOLCHAIN=gcc`.
