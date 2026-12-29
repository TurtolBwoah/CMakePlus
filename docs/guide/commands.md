# Commands

```text
kestrel [-C <dir>] [-v] <command> [options]
```

kestrel looks for `kestrel.toml` in the current folder and its parents, so commands work
from any folder inside the project. `kestrel --help` prints them all.

## All commands

| Command | What it does |
|---|---|
| [`build`](#build), [`test`](#test), [`clean`](#clean) | Build the project, run its tests, remove the outputs |
| [`options`](#options), [`show`](#show) | List the build script's options, print the project as Kestrel sees it |
| [`doctor`](#doctor), [`version`](#version) | Check the computer's setup, print the version |
| **[For build speed](commands-speed.md)** | |
| [`report`](commands-speed.md#report), [`explain`](commands-speed.md#explain), [`check`](commands-speed.md#check) | Show what took the time and why steps ran, check that unity builds and `std_pch` are safe |
| [`tune`](commands-speed.md#tune), [`templates`](commands-speed.md#templates), [`pch`](commands-speed.md#pch), [`pgo`](commands-speed.md#pgo) | Find faster settings, share templates, suggest a precompiled header, optimize with a profile |
| [`cache`](commands-speed.md#cache), [`watch`](commands-speed.md#watch), [`warm`](commands-speed.md#warm), [`ahead`](commands-speed.md#ahead) | Look after the cache, build before you ask |
| **[For projects and tools](commands-setup.md)** | |
| [`fetch`](commands-setup.md#fetch), [`deps`](commands-setup.md#deps), [`import cmake`](commands-setup.md#import-cmake) | Get packages, show what they contribute, start from a CMake project |
| [`ide vs`](commands-setup.md#ide-vs), [`graph`](commands-setup.md#graph), [`toolchain install`](commands-setup.md#toolchain-install) | Visual Studio files, the planned steps, a compiler |

Variables such as `KESTREL_TOOLCHAIN` are on the page about [environment variables](environment.md).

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
kestrel build [-c <config>] [-j N] [-k] [--explain] [--shard i/n] [--with <host>] [--flamegraph[=<file>]] [--install-flamegrapher] [--time-trace[=off]] [targets...]
```

Builds the named targets, or every target. It is the default command, so `kestrel` alone
builds.

| Option | Meaning |
|---|---|
| `-c`, `--config <name>` | Configuration (default: the first declared, else `debug`) |
| `-j`, `--jobs <n>` | Parallel jobs (default: Ninja's choice) |
| `-k`, `--keep-going` | Keep building after a failure |
| `--explain` | Print why each step runs |
| `--with <host>` | Compile on [another computer](caching.md#let-another-computer-help) too, over SSH |
| `--shard <i>/<n>` | Compile only the i-th of n parts, for [one build on several CI machines](caching.md#one-build-on-several-ci-machines) |
| `--flamegraph[=<file>]` | After the build, write a flame graph of step times as a [Flamegrapher](https://github.com/TurtolBwoah/Flamergrapher) file (default `out/<config>/build.flamegraph`; open it with `flamegrapher <file>` or by double-clicking). A `.svg`, `.html`, `.png` or `.json` name is converted with `flamegrapher convert`. If Flamegrapher is not installed, Kestrel asks to install it in the terminal before building, and does not build if you decline; without a terminal it stops with the install command |
| `--install-flamegrapher` | With `--flamegraph`: install Flamegrapher without asking if it is missing (or set `FLAMEGRAPHER_AUTO_INSTALL=1`) |
| `--time-trace[=off]` | Clang and clang-cl: trace every compile so `report` and the flame graph show the time per header. Stays on for this configuration until `--time-trace=off`. |

A build with nothing to do checks one hash and stops; it neither reads the sources nor plans
again. Every build that runs steps writes a Chrome trace to `out/<config>/trace.json`, which
`report` reads and [Perfetto](https://ui.perfetto.dev) opens.

## `test`

```text
kestrel test [-c <config>] [-j N] [-l <label>] [--exclude-label <label>] [--junit <file>] [--no-build] [--rerun] [--list] [tests...] [-- args...]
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
[`[target.X.test]`](manifest-targets.md#tests-targetnametest) make long test runs shorter:
`parallel_cases` splits one test program over the cores, and `inputs` keeps the last pass of a
test until something it depends on changes. Tests named on the command line always run.

While the rest is still building, `test` already builds and runs the tests that failed last time
and those that take so long that they would hold up the end.

## `clean`

```text
kestrel clean [-c <config>] [--all]
```

Removes the build outputs of one configuration, or with `--all` the `out/` and `.kestrel/`
folders.

## `options`

Lists the options that the project's [build script](scripting.md#options) declares, with their values.
Set one with the global option `-D <name>=<value>`.

## `show`

Prints, as TOML, the project that the [build script](scripting.md) describes.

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
| 3 | Internal error (a bug in kestrel; please report it) |
| 4 | `test`: a test failed or timed out |
