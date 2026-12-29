# Commands for build speed

Finding out what is slow, and making it faster. The guide to [faster builds](faster-builds.md) says when to
use which.

## `report`

```text
kestrel report [-c <config>] [--top N] [--pch] [--flamegraph[=<file>]]
kestrel report --against <commit> [--max-slower <seconds>] [-c <config>] [-j N]
```

Where the last build's time went: wall time and parallelism, the slowest compiles and links,
time per target and the critical path of a full build. After a `--time-trace` build it also
lists the most expensive headers (with the include they mostly come through) and the most
expensive template instantiations (`kestrel templates` finds the ones to share).

| Option | Meaning |
|---|---|
| `--top <n>` | Rows per table (default 10) |
| `--pch` | Suggest a precompiled header per target |
| `--flamegraph[=<file>]` | Also write the flame graph (`.flamegraph`, see `build`) |
| `--against <commit>` | Instead: what the changes since a commit or branch do to compile times, and which changed file is behind it |
| `--max-slower <s>` | With `--against`: exit with 1 when they add more than this many seconds |

`--against` checks the old version out into `.kestrel/against`, compiles up to 12 of the files that
the changes reach in both versions at the same time, three times each, and scales the result to all
of them. A slow or busy computer slows both sides, so small differences show. Git submodules stay
empty in the checkout. See [a budget for compile time](measuring.md#a-budget-for-compile-time).

## `explain`

```text
kestrel explain [-c <config>] <file or target>
kestrel explain <code>
kestrel explain --cache [-c <config>]
```

- With a file or target: what the file is in the build and whether building it would do
  work, with the reasons. A source shows its target and the `sources` pattern that listed it;
  a header shows the compiles that read it; an output shows the step that makes it. Nothing
  is built.
- With an error code such as `E0101` or `W0302`: what it means and how to fix it. Every error
  message ends with a pointer to this.
- With `--cache`: what Kestrel's own cache stores, why the other steps are not cached, and
  which machine-specific paths its keys contain.

## `tune`

```text
kestrel tune [--apply] [-c <config>] [-j N]
```

Finds out which speed settings suit the project: it makes full builds with `std_pch`,
`project_pch` and unity builds on or off, in turns with the settings so far, and says which ones win
by 3% or more. It also tries the next older `cxx_std` (from C++20 on), but only tells you
about it. It takes up to 17 full builds, in `out/tune`, without the cache; your own build
stays as it is. Settings that a target has itself are not varied.

`--apply` writes the winners into `kestrel.toml`.

## `templates`

```text
kestrel templates [-c <config>] [--top N]
kestrel templates <target> [--apply] [-c <config>] [--top N]
kestrel templates --share [-c <config>]
```

Lists template instantiations that three or more compiles repeat and that a target can
instantiate once instead, each with the header that would declare it. It reads the last traced
build, so run `kestrel build --time-trace` first (Clang or clang-cl).

`--apply` makes the edit for one target:

1. It compiles up to six of the affected files with and without the edit. If one no longer
   compiles, or the saving is under 1%, nothing in the project changes.
2. It adds `extern template` lines to the target's headers and writes
   `<target>_templates.cpp` with the instantiations. If no `sources` pattern matches that file,
   it is added to the manifest.
3. It builds the project. If that fails, every file is put back.

See [faster builds](less-code.md#shared-template-instantiations) for when it helps.

`--share` needs Kestrel Clang and a configuration without optimization, but no traced build and no
edit. It builds, chooses one source file per repeated inline function or template instantiation to
compile it for the others, writes the choice to `shared-functions.<config>.txt` next to the
manifest, and builds again. Later builds use the file as long as it exists. See
[one copy per function](release-builds.md#one-copy-per-function).

## `pch`

```text
kestrel pch <target> [--apply]
```

Shows the precompiled header suggested for a target. `--apply` writes it next to the
target's sources and sets `pch = ...` in the manifest.

## `pgo`

```text
kestrel pgo [-c <config>] -- <command> [<argument>...]
```

Profile-guided optimization with Clang. It builds the configuration (default `release`) so that its
programs record what runs, runs the command, writes the record to `profile.<config>.profdata`
next to the manifest, and builds again with it. The command should use your program the way
your users do, such as `kestrel pgo -- out/release/bin/protoc --cpp_out=gen all.proto`. Later builds of the
configuration use the file as long as it exists. See
[optimizing what runs](release-builds.md#optimizing-what-runs).

## `check`

```text
kestrel check --unity [-c <config>]
kestrel check --std-pch [-c <config>]
```

- `--unity` compiles every unity chunk, and every chunk member on its own, in throwaway folders
  and reports code that is not unity-safe (name collisions, missing includes), with a
  `unity_exclude` suggestion.
- `--std-pch` lists `#define`, `#undef` and `#pragma pack` lines that come before a standard
  include; with `std_pch = true` they would no longer affect the standard headers.

Both exit with 1 when they find a problem.

## `cache`

```text
kestrel cache [stats|gc|clear]
```

For Kestrel's own cache: `[cache] backend = "kestrel"`, and the precompiled standard headers of every project. `stats` (the default) shows the cache's size and any
quarantined step kinds, `gc` trims it to its quota, and `clear` empties it.

## `watch`

```text
kestrel watch [-c <config>] [-j N] [-k] [targets...]
```

Builds, then builds again whenever a file in the project changes (it waits until nothing has
changed for 200 ms, so an editor's save is one change), until you stop it with Ctrl+C. Each
round is an ordinary `kestrel build` run at low CPU priority, so a later `kestrel build`
finds the work done. Files in `out/` and in folders whose name starts with a dot are not
watched. A save during a build starts another build once that one ends.

## `warm`

```text
kestrel warm [-c <config>] [-j N] [-k] [<branch>]
```

Fetches `origin` and builds its main branch (or `<branch>`) in a checkout of its own, at low CPU
priority. Run it at night, and the first build after the morning's `git pull` takes everything from
the cache. Your checkout and its branches stay as they are. On battery it does nothing. It needs

```toml
[cache]
backend = "kestrel"
portable = true
```

and so GCC, Clang or MSVC. Nothing runs by itself; add it to `crontab -e`, for example:

```text
0 5 * * 1-5  cd ~/project && ~/.local/bin/kestrel warm
```

The checkout is a `git worktree` in `~/.cache/kestrel/warm` (`%LOCALAPPDATA%\kestrel\warm` on Windows);
`git worktree remove <folder>` takes it away.

## `ahead`

```text
kestrel ahead [-c <config>] <file>
```

For editors: compiles the text on standard input as the content of `<file>`, at low priority. A build after
that text was saved uses the result instead of compiling; see
[building while you type](small-edits.md#building-while-you-type). Without `-c` it uses the configuration that was
built last. It needs Clang (clang-cl or Kestrel Clang on Windows) and an earlier build, and it reports no compile errors.
