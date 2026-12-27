# Commands

```text
cmakeplus [-C <dir>] [-v] <command> [options]
```

cmakeplus looks for `cmakeplus.toml` in the current folder and its parents, so commands work
from any folder inside the project. `cmakeplus --help` prints the same list as this page.

## Global options

| Option | Meaning |
|---|---|
| `-C <dir>` | Run as if started in `<dir>` |
| `-p`, `--platform <name>` | Build for [another system](platforms.md), e.g. `android-arm64`, `ios` or a target triple. Outputs go to `out/<platform>/<config>`. Also allowed after the command |
| `-v`, `--verbose` | Print full command lines and more detail |
| `--log=debug` | Debug logging, including the time of each planning phase |
| `-D <name>=<value>` | Set an [option](scripting.md#options) of the project's build script. It stays set until `-D <name>=` goes back to the default. |
| `--refresh-toolchain` | Run toolchain discovery again instead of using the cached result |
| `-h`, `--help` | Show the help |

## `build`

```text
cmakeplus build [-c <config>] [-j N] [-k] [--explain] [--flamegraph[=<file>]] [--install-flamegrapher] [--time-trace[=off]] [targets...]
```

Builds the named targets, or every target. It is the default command, so `cmakeplus` alone
builds.

| Option | Meaning |
|---|---|
| `-c`, `--config <name>` | Configuration (default: the first declared, else `debug`) |
| `-j`, `--jobs <n>` | Parallel jobs (default: Ninja's choice) |
| `-k`, `--keep-going` | Keep building after a failure |
| `--explain` | Print why each step runs |
| `--flamegraph[=<file>]` | After the build, write a flame graph of step times as a [Flamegrapher](https://github.com/TurtolBwoah/Flamergrapher) file (default `out/<config>/build.flamegraph`; open it with `flamegrapher <file>` or by double-clicking). A `.svg`, `.html`, `.png` or `.json` name is converted with `flamegrapher convert`. If Flamegrapher is not installed, CMake+ asks to install it in the terminal before building, and does not build if you decline; without a terminal it stops with the install command |
| `--install-flamegrapher` | With `--flamegraph`: install Flamegrapher without asking if it is missing (or set `FLAMEGRAPHER_AUTO_INSTALL=1`) |
| `--time-trace[=off]` | Clang and clang-cl: trace every compile so `report` and the flame graph show the time per header. Stays on for this configuration until `--time-trace=off`. |

A build with nothing to do checks one hash and stops; it neither reads the sources nor plans
again. Every build that runs steps writes a Chrome trace to `out/<config>/trace.json`, which
`report` reads and [Perfetto](https://ui.perfetto.dev) opens.

## `test`

```text
cmakeplus test [-c <config>] [-j N] [-l <label>] [--exclude-label <label>] [--junit <file>] [--no-build] [--rerun] [--list] [tests...] [-- args...]
```

Builds the selected test targets (`type = "test"`) and their dependencies, runs them in
parallel and prints a summary. Each test runs with the timeout of its `[target.X.test]`
table; when it expires, the test and every process it started are stopped.

| Option | Meaning |
|---|---|
| `-c`, `--config <name>` | Configuration |
| `-j`, `--jobs <n>` | Parallel jobs, for building and for running tests |
| `-l`, `--label <label>` | Run only tests with this label (repeatable) |
| `--exclude-label <label>` | Skip tests with this label (repeatable) |
| `--junit <file>` | Write a JUnit XML report |
| `--no-build` | Run without building first |
| `--rerun` | Also run the tests whose last pass still stands (see `inputs` below) |
| `--list` | List the selected tests and exit |
| `-- <args...>` | Pass the remaining arguments to every test |

Output of failed tests is printed; with `-v`, the output of every test.

Tests that failed last time, and tests whose program is new or changed, start first, unless a
longer test must start now to finish with the others. Two keys of
[`[target.X.test]`](manifest.md#tests-targetnametest) make long test runs shorter:
`parallel_cases` splits one test program over the cores, and `inputs` keeps the last pass of a
test until something it depends on changes. Tests named on the command line always run.

While the rest is still building, `test` already builds and runs the tests that failed last time
and those that take so long that they would hold up the end.

## `clean`

```text
cmakeplus clean [-c <config>] [--all]
```

Removes the build outputs of one configuration, or with `--all` the `out/` and `.cmakeplus/`
folders.

## `explain`

```text
cmakeplus explain [-c <config>] <file or target>
cmakeplus explain <code>
cmakeplus explain --cache [-c <config>]
```

- With a file or target: what the file is in the build and whether building it would do
  work, with the reasons. A source shows its target and the `sources` pattern that listed it;
  a header shows the compiles that read it; an output shows the step that makes it. Nothing
  is built.
- With an error code such as `E0101` or `W0302`: what it means and how to fix it. Every error
  message ends with a pointer to this.
- With `--cache`: what CMake+'s own cache stores, why the other steps are not cached, and
  which machine-specific paths its keys contain.

## `report`

```text
cmakeplus report [-c <config>] [--top N] [--pch] [--flamegraph[=<file>]]
cmakeplus report --against <commit> [--max-slower <seconds>] [-c <config>] [-j N]
```

Where the last build's time went: wall time and parallelism, the slowest compiles and links,
time per target and the critical path of a full build. After a `--time-trace` build it also
lists the most expensive headers (with the include they mostly come through) and the most
expensive template instantiations (`cmakeplus templates` finds the ones to share).

| Option | Meaning |
|---|---|
| `--top <n>` | Rows per table (default 10) |
| `--pch` | Suggest a precompiled header per target |
| `--flamegraph[=<file>]` | Also write the flame graph (`.flamegraph`, see `build`) |
| `--against <commit>` | Instead: what the changes since a commit or branch do to compile times, and which changed file is behind it |
| `--max-slower <s>` | With `--against`: exit with 1 when they add more than this many seconds |

`--against` checks the old version out into `.cmakeplus/against`, compiles up to 12 of the files that
the changes reach in both versions at the same time, three times each, and scales the result to all
of them. A slow or busy computer slows both sides, so small differences show. Git submodules stay
empty in the checkout. See [a budget for compile time](faster-builds.md#a-budget-for-compile-time).

## `pch`

```text
cmakeplus pch <target> [--apply]
```

Shows the precompiled header suggested for a target. `--apply` writes it next to the
target's sources and sets `pch = ...` in the manifest.

## `templates`

```text
cmakeplus templates [-c <config>] [--top N]
cmakeplus templates <target> [--apply] [-c <config>] [--top N]
cmakeplus templates --share [-c <config>]
```

Lists template instantiations that three or more compiles repeat and that a target can
instantiate once instead, each with the header that would declare it. It reads the last traced
build, so run `cmakeplus build --time-trace` first (Clang or clang-cl).

`--apply` makes the edit for one target:

1. It compiles up to six of the affected files with and without the edit. If one no longer
   compiles, or the saving is under 1%, nothing in the project changes.
2. It adds `extern template` lines to the target's headers and writes
   `<target>_templates.cpp` with the instantiations. If no `sources` pattern matches that file,
   it is added to the manifest.
3. It builds the project. If that fails, every file is put back.

See [faster builds](faster-builds.md#shared-template-instantiations) for when it helps.

`--share` needs CMake+ Clang and a configuration without optimization, but no traced build and no
edit. It builds, chooses one source file per repeated inline function or template instantiation to
compile it for the others, writes the choice to `shared-functions.<config>.txt` next to the
manifest, and builds again. Later builds use the file as long as it exists. See
[one copy per function](faster-builds.md#one-copy-per-function).

## `pgo`

```text
cmakeplus pgo [-c <config>] -- <command> [<argument>...]
```

Profile-guided optimization with Clang. It builds the configuration (default `release`) so that its
programs record what runs, runs the command, writes the record to `profile.<config>.profdata`
next to the manifest, and builds again with it. The command should use your program the way
your users do, such as `cmakeplus pgo -- out/release/bin/protoc --cpp_out=gen all.proto`. Later builds of the
configuration use the file as long as it exists. See
[optimizing what runs](faster-builds.md#optimizing-what-runs).

## `tune`

```text
cmakeplus tune [--apply] [-c <config>] [-j N]
```

Finds out which speed settings suit the project: it makes full builds with `std_pch`,
`project_pch` and unity builds on or off, in turns with the settings so far, and says which ones win
by 3% or more. It also tries the next older `cxx_std` (from C++20 on), but only tells you
about it. It takes up to 17 full builds, in `out/tune`, without the cache; your own build
stays as it is. Settings that a target has itself are not varied.

`--apply` writes the winners into `cmakeplus.toml`.

## `check`

```text
cmakeplus check --unity [-c <config>]
cmakeplus check --std-pch [-c <config>]
```

- `--unity` compiles every unity chunk, and every chunk member on its own, in throwaway folders
  and reports code that is not unity-safe (name collisions, missing includes), with a
  `unity_exclude` suggestion.
- `--std-pch` lists `#define`, `#undef` and `#pragma pack` lines that come before a standard
  include; with `std_pch = true` they would no longer affect the standard headers.

Both exit with 1 when they find a problem.

## `deps`

```text
cmakeplus deps [show|install]
```

`show` (the default) lists what each vcpkg package contributes: include folders, defines and
libraries. `install` runs `vcpkg install` even when nothing changed.

## `cache`

```text
cmakeplus cache [stats|gc|clear]
```

For `[cache] backend = "cmakeplus"`. `stats` (the default) shows the cache's size and any
quarantined step kinds, `gc` trims it to its quota, and `clear` empties it.

## `watch`

```text
cmakeplus watch [-c <config>] [-j N] [-k] [targets...]
```

Builds, then builds again whenever a file in the project changes (it waits until nothing has
changed for 200 ms, so an editor's save is one change), until you stop it with Ctrl+C. Each
round is an ordinary `cmakeplus build` run at low CPU priority, so a later `cmakeplus build`
finds the work done. Files in `out/` and in folders whose name starts with a dot are not
watched. A save during a build starts another build once that one ends.

## `ahead`

```text
cmakeplus ahead [-c <config>] <file>
```

For editors: compiles the text on standard input as the content of `<file>`, at low priority. A build after
that text was saved uses the result instead of compiling; see
[building while you type](faster-builds.md#building-while-you-type). Without `-c` it uses the configuration that was
built last. It needs Clang and an earlier build, and it reports no compile errors.

## `fetch`

```text
cmakeplus fetch [-c <config>]
```

For `[cache] backend = "cmakeplus"` with a `remote`. Looks up every cacheable step whose outputs
are missing or older than its sources and downloads the remote's results into the local cache,
many at a time, without building. The next build then finds them locally. `build` downloads
what it needs by itself, so `fetch` is for running ahead of time, for example from a git hook:

```sh
# .git/hooks/post-merge and .git/hooks/post-checkout
cmakeplus fetch >/dev/null 2>&1 &
```

## `import cmake`

```text
cmakeplus import cmake <build-dir> [-o <file>] [--force]
```

Drafts a `cmakeplus.toml` from a configured CMake build folder. See
[Migrating from CMake](migrating-from-cmake.md).

| Option | Meaning |
|---|---|
| `-o`, `--output <file>` | Where to write it (`-` for standard output; default: `cmakeplus.toml` in the CMake source folder) |
| `--force` | Overwrite an existing file |

## `options`

Lists the options that the project's [build script](scripting.md#options) declares, with their values.
Set one with the global option `-D <name>=<value>`.

## `show`

Prints, as TOML, the project that the [build script](scripting.md) describes.

## `ide vs`

Writes Visual Studio "Open Folder" files (`.vs/tasks.vs.json`, `.vs/launch.vs.json`,
`CppProperties.json`): Build runs cmakeplus, F5 debugs any program or test, and IntelliSense
gets the include folders and defines.

## `graph`

```text
cmakeplus graph [-c <config>] [--dot]
```

Prints the planned steps, or with `--dot` the target graph in Graphviz format
(`cmakeplus graph --dot | dot -Tsvg -o graph.svg`).

## `toolchain install`

```text
cmakeplus toolchain install [--force]
```

Downloads CMake+ Clang, the tuned Clang that CMake+ uses by default on Linux x64 and Windows x64, into
`~/.local/share/cmakeplus/clang/<version>` on Linux or `%LOCALAPPDATA%\cmakeplus\clang\<version>` on
Windows (or `CMAKEPLUS_CLANG_DIR`), after checking its SHA-256. It is upstream Clang built with
profile-guided optimization, ThinLTO and a faster memory allocator: the same compiler and the same output,
only faster. On Windows it is `clang-cl`, used with the MSVC headers, libraries and linker. `--force` reinstalls it.

When a build would use CMake+ Clang and it is missing, `cmakeplus build` in a terminal offers to
install it, and asks once more ("are you sure?") before building without it. A "no" is remembered.
Scripts and CI fall back to the system compiler quietly; set `CMAKEPLUS_CLANG_AUTO_INSTALL=1` to
install it there. To opt out for a project, set `[toolchain] prefer`; for one shell, set
`CMAKEPLUS_TOOLCHAIN=gcc`.

## `doctor`

Shows the selected toolchain and Ninja and, on Windows, whether Defender real-time scanning
covers the project and whether it is on a Dev Drive.

## `version`

Prints the version.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | Success |
| 1 | The build failed, or a `check` found a problem |
| 2 | Wrong usage, or an error in the manifest or project |
| 3 | Internal error (a bug in cmakeplus; please report it) |
| 4 | `test`: a test failed or timed out |

## Environment variables

| Variable | Meaning |
|---|---|
| `CMAKEPLUS_TOOLCHAIN` | Compiler families to try, e.g. `clang-cl` (overrides `[toolchain] prefer`; default `cmakeplus-clang,gcc,clang` on Linux, `cmakeplus-clang,msvc,gcc,clang` on Windows, `clang,gcc` on macOS) |
| `CMAKEPLUS_PLATFORM` | The [system to build for](platforms.md) without `--platform` |
| `ANDROID_NDK_HOME`, `EMSDK`, `WASI_SDK_PATH` | Where the compilers for Android and WebAssembly are |
| `CMAKEPLUS_CLANG_DIR` | Where CMake+ Clang is installed (default `~/.local/share/cmakeplus/clang/<version>`, on Windows `%LOCALAPPDATA%\cmakeplus\clang\<version>`) |
| `CMAKEPLUS_CLANG_AUTO_INSTALL` | `1`: install CMake+ Clang without asking when a build would use it |
| `CMAKEPLUS_LINKER` | GCC/Clang on Linux: `auto`, `mold`, `lld`, `gold`, `bfd` or `wild` (overrides `[toolchain] linker`) |
| `CMAKEPLUS_TOKEN_CUTOFF` | `0` turns off skipping compiles after comment-only edits |
| `CMAKEPLUS_NINJA` | The Ninja to use when none sits next to cmakeplus |
| `CMAKEPLUS_CACHE_MODE` | `read-only` or `read-write` for a `[cache] remote` (default: write on CI only) |
| `CMAKEPLUS_CACHE_DIR` | Folder of CMake+'s own cache (default: the user cache folder) |
| `CMAKEPLUS_CACHE_MAX_SIZE` | Its quota, e.g. `20G` (default `10G`) |
| `CMAKEPLUS_CACHE_VERIFY` | Share of cache hits to rebuild and compare (default `0.01`, remote hits `0.05`; `0` turns it off) |
| `CMAKEPLUS_CACHE_TOKEN` | Bearer token for an http(s) remote of the `cmakeplus` backend |
| `VCPKG_ROOT` | vcpkg folder, unless `[vcpkg] root` is set |
| `CI`, `TF_BUILD`, `JENKINS_URL` | Mark a CI machine, which writes to a shared cache in `mode = "auto"` |
