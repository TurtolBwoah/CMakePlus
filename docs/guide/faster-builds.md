# Faster builds

Measure first, then pick the tool that fits.

## Finding where the time goes

Every build that runs steps records them. Afterwards:

```console
> cmakeplus report
```

shows the build's wall time and parallelism, the slowest compiles and links, time per target,
and the critical path (the chain of steps that a full build cannot run faster than).

For a picture, write a flame graph: targets stacked on the whole build, then folders and
files, each as wide as its time. Hover a frame for its time, click to zoom.

```console
> cmakeplus build --flamegraph
flame graph: out/debug/build.flamegraph (open it with: flamegrapher out/debug/build.flamegraph)
```

With Clang or clang-cl, `--time-trace` goes one level deeper: every compile records how long
each header took, `report` lists the most expensive headers, and the flame graph shows each
file's includes above it.

```console
> cmakeplus build --time-trace
> cmakeplus report
...
Most expensive headers (412 traced compiles, 3m10s compiling; Clang -ftime-trace):
...
> cmakeplus build --time-trace=off
```

It stays on for the configuration until `--time-trace=off`, and traced compiles bypass the
cache so the times are real.

`--explain` on a build, and `cmakeplus explain <file>`, say why a step runs when you expected
it not to.

## Precompiled headers

A precompiled header (PCH) parses a set of headers once per target instead of once per
source file. It pays off when many sources include the same large headers.

```toml
[target.game]
type = "executable"
sources = ["src/**/*.cpp"]
pch = "src/pch.h"
```

CMake+ builds the PCH once and force-includes it into every C++ file of the target, so
sources need no `#include "pch.h"`. Other targets with the same compile settings can share it
with `pch_reuse_from = "game"`.

Not sure what to put in it? `cmakeplus report --pch` ranks the headers each target includes
most (by measured parse time after a `--time-trace` build), and `cmakeplus pch game --apply`
writes the suggested header and sets `pch` for you.

### Only the standard library

```toml
[target.game]
std_pch = true
```

precompiles the standard headers the target's sources include, with no header to write.
It is cheap to turn on everywhere: with GCC and Clang, all `std_pch` targets with the same
compile settings share one precompiled header (include folders and the project's own
defines don't count, since standard headers don't depend on them), so a project of many
small libraries builds it once or twice, not once per target. On CMake+'s own code this cut
a full debug build from 69 s to 51 s. With MSVC each target still builds its own.
Check first that no source defines macros that should affect standard headers (such as
`_USE_MATH_DEFINES` or `NOMINMAX`) before including them: `cmakeplus check --std-pch` lists
them.

## `import std`

With C++23, sources can replace standard includes with `import std;`:

```toml
[project]
cxx_std = "c++23"

[target.game]
import_std = true
```

CMake+ builds the standard library module once per set of compile settings and shares it
between targets. It works with MSVC and with Clang using libc++
(`compile_options = ["-stdlib=libc++"]`).

## Unity builds

A unity build compiles several source files as one, so shared headers are parsed once per
chunk. Turn it on per configuration, typically for release or CI builds:

```toml
[configs.release]
unity = { enabled = true, batch = 16 }
```

- Chunks are stable: adding a file changes about one chunk, not all of them.
- A file you edit leaves its chunk and compiles on its own until it is committed, so editing
  stays fast.
- Files that are not unity-safe (static functions with the same name in two files, a missing
  include hidden by another file) can be left out with `unity_exclude = ["src/legacy/*.cpp"]`.
  `cmakeplus check --unity` finds them.
- `compile_commands.json` still lists every file, so editors are unaffected.

## Caching

A compile cache makes clean builds, branch switches and CI much faster. See
[Build caching](caching.md).

## Early cutoff

Nothing to configure: when an edit leaves an object file unchanged (a comment, say), the
archive and link steps after it are skipped. Likewise, editing a DLL's implementation does
not relink the programs that use it when its import library did not change.

## Windows: Defender and Dev Drive

Real-time virus scanning can slow builds a lot. `cmakeplus doctor` says whether Defender
scans the project folder and whether it is on a Dev Drive, which Windows scans in a faster
mode.
