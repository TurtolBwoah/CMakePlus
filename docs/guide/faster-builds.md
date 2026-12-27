# Faster builds

Measure first, then pick the tool that fits. The quickest start is `cmakeplus tune`: it times the
settings below on your project and says which ones win (add `--apply` to keep them).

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
each header and each template instantiation took, `report` lists the most expensive ones, and
the flame graph shows each file's includes above it.

```console
> cmakeplus build --time-trace
> cmakeplus report
...
Most expensive headers (112 traced compiles, 3m37s compiling; Clang -ftime-trace):
      total  compiles    average  header
    8.97 s        31     289 ms  cmakeplus/model/model.hpp  (88% via cmakeplus/graph/graph.hpp)

Most expensive templates (1m31s instantiating, 42% of compiling):
      total  compiles  template
   39.16 s        78  std::vector
  By instantiation:
    4.16 s        73  std::vector<cmakeplus::diag::Error>::insert<...>
> cmakeplus build --time-trace=off
```

"via" names the include that brings in most of a header's cost: often one `#include` in one
header is the one worth removing. An instantiation repeated in many compiles can be shared: see
[below](#shared-template-instantiations).

It stays on for the configuration until `--time-trace=off`, and traced compiles bypass the
cache so the times are real.

`--explain` on a build, and `cmakeplus explain <file>`, say why a step runs when you expected
it not to.

## A budget for compile time

One `#include` in a popular header can slow down every build from then on.
`cmakeplus report --against main` compares compile times with the commit your branch started
from, and names the file:

```console
> cmakeplus report --against main --max-slower 1
compile time of what the changes since eeb8b27337e3 reach (48 compiles): 5.72 s before, 8.07 s now (+2.35 s, +41.0%)

    change  compiles  changed file that they read
   +2.35 s        48  util/logging.h (now includes <regex>)
error: that is more than the 1.00 s that --max-slower allows
```

In CI, run it for each pull request, with a checkout that has the history (`fetch-depth: 0` with
GitHub's checkout action). The seconds are compile time summed over all cores.

## Letting an AI agent look for build time

An agent such as Claude Code can do the measuring and the trying. Commit first, then ask for
something like this:

```text
Make full builds of this project faster. Read `cmakeplus report` after a build with --time-trace,
and pick the biggest cost. Change one thing at a time, build, run the tests, and check each
change with `cmakeplus report --against HEAD`. Undo what does not help. Stop after three
changes in a row that do not help, and list every change with its time before and after.
```

On yaml-cpp (one try) this took a full build from 4.9 to 4.3 s: its tests spell out 4,600 mock calls,
which now go through ten small functions. Splitting the two largest test files, the
obvious idea, gained nothing. So insist on measurements.

## Shared template instantiations

Every source file that uses `Matrix<float>` compiles its member functions again, and the linker
throws all copies but one away. After a `--time-trace` build, `cmakeplus templates` lists the
instantiations that several files repeat, and `cmakeplus templates <target> --apply` moves a
target's into one source file:

```cpp
// matrix.hpp, before the include guard ends
extern template class geo::Matrix<float>;

// geo_templates.cpp
#include "../include/geo/matrix.hpp"

template class geo::Matrix<float>;
```

It helps most with your own templates whose functions are long and defined outside the class,
and with function templates. It does little for small standard library types such as
`std::vector<Point>`: functions defined inside a class are inline, so every file still
instantiates them and only their code generation is saved. That is why `--apply` measures
first and changes nothing when the saving is under 1%.

Things to know:

- With clang-cl, the default on Windows, only class templates are found, not function templates.
- Changing one of the edited headers still rebuilds everything that includes it, as before.
- In optimized builds the compiler can no longer inline the shared functions that are not
  inline into other files. If a small function is on a hot path, mark it `inline`.
- Build your other configurations and platforms afterwards. Explicit instantiation compiles
  every member of a class, and another compiler or standard library can reject one.
- To undo it, delete `<target>_templates.cpp`, the `extern template` lines and, if it was
  added, the file's entry in the manifest.

## One copy per function

Without optimization, a compiler writes a copy of every inline function and template instantiation
into each object file that uses it, and the linker throws all copies but one away. CMake+ Clang can
leave the extra copies out. Run this once for your debug configuration, and commit the file it
writes:

```text
$ cmakeplus templates --share
wrote shared-functions.debug.txt: 4954 functions are now compiled once for all files that use them; the object files went from 55.6 to 34.9 MB
```

Clean debug builds then take less time (4 cores, CMake+ Clang): protobuf 6.9 instead of 7.9
seconds, Apache Arrow 39 instead of 45, CMake+ itself 24 instead of 29. It helps when a library or
program has many files that use the same templates; abseil, which is many libraries of a few files,
gained nothing.

Things to know:

- It works on Linux with CMake+ Clang and without optimization, unity builds or C++20 modules. Other compilers
  ignore the file.
- The functions of a static library are shared among its own files, those of a program or a shared
  library among everything that is always linked into it.
- When an edit removes the use that made a file compile a function for the others, the build
  notices and compiles the files that need it again. Each time, a bit less is shared, so run
  `cmakeplus templates --share` again now and then.
- To undo it, delete `shared-functions.<config>.txt`.

## Optimizing what runs

Most code of a program never runs in normal use, but an optimized build spends as much time on it as on the
rest. With a profile, Clang optimizes what runs often better than before, and compiles functions
that never ran without optimization. Make the profile with a typical run of your program:

```text
cmakeplus pgo -- out/release/bin/protoc --cpp_out=gen all.proto
```

A clean release build of protobuf then takes 12.0 instead of 14.0 seconds (4 cores, Clang 23), and
`protoc` itself runs 8 to 11% faster.

Things to know:

- **Code that the command did not run is slow**, about as slow as in a debug build. Make the command use every
  part of the program whose speed matters; it can be a script that runs several programs.
- It needs Clang (not clang-cl) with its profile runtime and `llvm-profdata`: on Debian and Ubuntu the packages
  `libclang-rt-<version>-dev` and `llvm-<version>`.
  Other compilers ignore the file.
- After an edit, changed and new functions are optimized as without a profile. Run `cmakeplus pgo`
  again now and then.
- Before Clang 19, functions that never ran are optimized all the same.
- An older Clang than the one that made the profile may not read it.
- Commit `profile.<config>.profdata` to use it everywhere, or delete it to stop.

## Fast code generation

CMake+ Clang on Linux ships [TPDE](https://github.com/tpde2/tpde), which turns unoptimized code into machine code
much faster than LLVM does. It writes no debug information, so it suits a configuration for
building and running tests:

```toml
[configs.fast]
inherits = "debug"
debug_info = "none"
codegen = "fast"
```

| Clean build, 4 cores | `standard` | `fast` |
|---|---|---|
| Arrow | 38.9 s | 27.3 s |
| CMake+ | 20.2 s | 17.5 s |
| protobuf | 5.7 s | 4.9 s |

Files that TPDE cannot handle, such as those with inline assembly or vector instructions, are compiled the usual way.
Other compilers ignore the setting; `cmakeplus doctor` tells whether yours has the "fast code generator".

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
[defaults]
std_pch = true
```

precompiles the standard headers that your sources and your own headers include, with no
header to write. It is the largest single saving for most C++ projects: with it, full debug
builds of abseil, re2, leveldb and yaml-cpp took 28 to 58% less time than with CMake and the
same compiler. `cmakeplus import cmake` writes it for you.

A target can say `std_pch = false`, or be the only one with `std_pch = true`. The project-wide
setting leaves out targets that have a `pch`, and sources that define a macro the standard
headers read (such as `_USE_MATH_DEFINES` or `_GLIBCXX_DEBUG`), themselves or in a header of yours. It also does nothing for
fewer than four source files. Macros that only silence warnings of Microsoft's headers, such as
`_CRT_SECURE_NO_WARNINGS`, are fine: once one file of a target defines one, it holds for the
standard headers in the whole target.

With it, every source sees the standard headers of all of them. Rarely, that breaks code: a
global function or variable of yours has the name of one in the standard library (`y1`, `count`
with `using namespace std;`), or a call such as `abs(x)` finds a better overload. Set
`std_pch = false` for that target. Build once without it to find missing `#include` lines.

It is cheap to turn on everywhere: all `std_pch` targets with the same
compile settings share one precompiled header (include folders and the project's own
defines don't count, since standard headers don't depend on them), so a project of many
small libraries builds it once or twice, not once per target. On CMake+'s own code this cut
a full debug build from 69 s to 51 s with Clang on Linux, and from 61 s to 41 s with MSVC.
With `std_pch = true` in a target itself, check first that no source defines macros that should affect standard headers (such as
`_USE_MATH_DEFINES` or `NOMINMAX`) before including them: `cmakeplus check --std-pch` lists
them.

With GCC, CMake+ also has the compiler instantiate the templates that the precompiled headers use while it
makes them (Clang does so by itself). Plain GCC repeats that in every source file: with this, full debug
builds of rocksdb, protobuf, abseil and bullet took 11 to 22% less time. CMake+ builds a small GCC plugin for this in
`.cmakeplus/toolchains` and tries it out once. Where it does not work (GCC 14.0 to 14.2, or a GCC without
plugins), builds go on as usual; `cmakeplus doctor` shows it under `pch plugin`.

On Windows, C++20 projects whose sources use `std::format` or `std::print` gain more. Microsoft's library makes
each source that formats anything compile some 560 functions behind it again. With `std_pch`, one generated file
compiles them (`cmakeplus_format.cxx`, next to the precompiled header), and all programs and libraries link it.
CMake+'s own release build took 18% less time with it with MSVC. Programs format as fast as before. With Clang only
builds without optimization do this (9% less time), since Clang makes faster programs when it sees that code in every source.
`std::format_to`, `std::wstring` formatting and formatting with a `std::locale` still compile in every source that uses them.

### Your own headers

```toml
[defaults]
std_pch = true
project_pch = true
```

also precompiles headers of the project itself, with nothing to write or maintain. CMake+ reads the
sources, finds the headers that many of them include, and precompiles up to a few sets of those when
that clearly saves more than it costs. Targets with the same compile settings share them, also when their
`defines` differ in names that the headers do not test. Full debug
builds took 54% less time with it than with `std_pch` alone for rocksdb, and 40% less for protobuf. On
Windows it was 58% and 47% with MSVC, and 25% and 18% or more with Clang.
With Clang on Linux and macOS, each one adds to the precompiled standard headers instead of repeating them, so
small headers pay off too: about 10% less time for abseil, re2 and CMake+ itself. With other compilers CMake+
precompiles none in such projects.
`cmakeplus import cmake` writes it for you. It needs `std_pch`, and a target can say
`project_pch = false`.

Unlike with `pch`, sources see nothing new:

- A source only uses a precompiled header if it includes every header in it anyway. So editing a
  header rebuilds the files that include it, and no others.
- A source is left out when it defines a macro that one of those headers reads, or includes them in
  another order where that matters, inside braces, or after a header that a build step writes. On Windows
  that includes the macros of `<windows.h>` and other system headers.
- A header that does not compile on its own is found during the build: CMake+ goes on without
  precompiling it, and remembers that in `out/<config>/pch-unsafe.txt` until `cmakeplus clean`.

What it does not notice: a header of yours that behaves differently after a system header that it does not
include itself (on Linux and macOS), for example with `#ifdef PATH_MAX`. Set `project_pch = false` for
such a target.

The choice stays the same from build to build (`out/<config>/project-pch.txt`), so that editing does not
recompile files for a slightly better one. Sources join and leave as their includes change. `cmakeplus clean`
starts over. Unity builds and targets with `import_std` don't use it.

## Sources used by several targets

Nothing to configure. When targets compile the same source with the same settings, such as a
`test_main.cpp` in every test program, or a static and a shared library of the same sources,
CMake+ compiles it once and links the object into each. Different `defines`, `includes` or
options make it a compile of its own. On Linux, static and shared libraries use the same
settings by default.

## `import std`

With C++23, sources can replace standard includes with `import std;`:

```toml
[project]
cxx_std = "c++23"

[target.game]
import_std = true
```

CMake+ builds the standard library module once per set of compile settings and shares it
between targets. It works with:

- MSVC (Visual Studio 2022 17.5 or later), and clang-cl 20 or later (Visual Studio 2022 ships 19);
- GCC 15 or later, and Clang with the standard library of GCC 15 or later;
- Clang with libc++ 17 or later (`"-stdlib=libc++"` in `compile_options` and `link_options`).

`std.compat` is not provided.

## C++20 modules

Module files are sources like any other. List them, and CMake+ works out the order:

```toml
[target.math]
type = "static"
sources = ["math/*.cppm", "math/*.cpp"]

[target.app]
type = "executable"
sources = ["src/*.cpp"]
deps = ["math"]  # its sources can `import` the modules of math
```

- Interfaces and partitions go in files ending in `.cppm`, `.ixx`, `.ccm`, `.cxxm`, `.c++m`,
  `.mpp` or `.mxx`. A target takes part in modules when it has such a file, or depends on a
  target that has.
- A source can import the modules of its own target and of every target it depends on,
  directly or not. Module names must be unique within a target (E0427).
- CMake+ reads the `import` and `module` lines itself while it plans, so there are no scanning
  steps. It does not evaluate `#if`: an import in any branch counts.
- After a comment edit in an interface nothing is compiled with GCC, CMake+ Clang and other
  Clangs from version 21 on. With MSVC and older clang-cl the files that import it are compiled
  again.
- Xcode's Clang has no C++20 modules (E0428). On a Mac, `brew install llvm` and set `CXX` to its `clang++`.
- It works with GCC 14 or later (a newer one when modules include large standard headers such as
  `<format>`, which GCC 14 can fail on), Clang 16 or later (17 for the comment edits), clang-cl 19 or
  later, and MSVC.

Sources that declare or import a module don't use precompiled headers and stay out of unity
chunks. Header units (`import <vector>;`) and modules in sources that a `generate` step writes
are not supported.

## Unity builds

A unity build compiles several source files as one, so shared headers are parsed once per
chunk. Turn it on per configuration, typically for release or CI builds:

```toml
[configs.release]
unity = { enabled = true }
```

It pays off in projects with large headers of their own. RocksDB's release build went from 100 s to
42 s on 4 cores; for abseil, leveldb and yaml-cpp, where `std_pch` already saves most of the parsing, it changed little.

- Chunks have about 16 files, or 4 to 8 in projects with fewer than 128 source files, so that every core
  has work. `batch = 16` sets the number yourself.
- Targets that compile the same sources with the same settings share the chunks.
- Chunks are stable: adding a file changes about one chunk, not all of them.
- A file you edit leaves its chunk and compiles on its own until it is committed, so editing
  stays fast.
- Files that clash with others (static functions with the same name in two files, or a chunk that
  needs a symbol the program lacks) are found during the build: CMake+ takes them out of their chunk,
  finishes the build and names them. It remembers them in `out/<config>/unity-unsafe.txt` until
  `cmakeplus clean`. List them in `unity_exclude = ["src/legacy/*.cpp"]`, and a new checkout
  does not have to find them again.
- What still compiles but means something else is not noticed, such as a macro or a
  `using namespace` that reaches the next file. Run your tests on the unity build.
  `cmakeplus check --unity` also finds missing includes that another file hides.
- `compile_commands.json` still lists every file, so editors are unaffected.

## Caching

A compile cache makes clean builds, branch switches and CI much faster. See
[Build caching](caching.md).

## Early cutoff

Nothing to configure: when an edit leaves an object file unchanged (a comment, say), the
archive and link steps after it are skipped. Likewise, editing a DLL's implementation does
not relink the programs that use it when its import library did not change.

## Comment edits do not recompile

Nothing to configure. When an edit only changes comments, or whitespace that moves no code
(text after the last character of a line, a comment appended at the end of a file), CMake+
proves the compiler would see the same tokens at the same lines and columns, and skips the
compiles that read the file: fixing a doc comment in a header everything includes costs
milliseconds instead of a full rebuild. An edit that moves code (a new line above it, a
re-indent) recompiles as usual, because line numbers end up in debug info and `__LINE__`.

This applies to the project's own C and C++ files, but not to module interfaces, with GCC, MSVC, clang-cl 15 or later, and Clang 21 or
later (CMake+ Clang is 23). Files that use `__TIMESTAMP__` turn it off. Set `CMAKEPLUS_TOKEN_CUTOFF=0`
to always recompile.

Clang and MSVC store a checksum of each source file in debug info, so there a comment does
change the objects:

- CMake+ tells Clang 21 or later to leave the checksums out, so a debugger cannot warn that a
  source file changed after the build. `compile_options = ["-Xclang", "-gsrc-hash=md5"]` brings
  them back, and comment edits then compile again. On Linux, older Clang always compiles again
  when debug info is on.
- With MSVC and older clang-cl, CMake+ writes the new checksum over the old one in the objects,
  libraries and PDBs. When it cannot (a debugger has the PDB open, `determinism = "strict"`, the CMake+ cache is on,
  or the compile options include `/Zi`, `/GL` or `/ZH`), it compiles as usual.

`cmakeplus explain` describes what Ninja alone would do, so after a comment edit it can show
steps that `cmakeplus build` then skips.

After a comment edit in a precompiled header, the next build that compiles something first
precompiles that header again. The files that use it stay as they are. With MSVC even that is not needed:
CMake+ writes the new checksum into the precompiled header too.

## No-op builds

When nothing changed since the last successful build of the same targets, `cmakeplus build`
does not start Ninja at all: it already checked every input, and also checks that every output
is still there and unchanged.

## Building while you type

An editor can give CMake+ the text of a file before it is saved:

```text
cmakeplus ahead src/table.cpp < unsaved-text
```

This compiles the text at low priority, exactly as a build would after saving it, and keeps the object
in `out/<config>/ahead`. When the next `cmakeplus build` finds that same text in the file, and the same headers
and settings, it takes the object instead of compiling. Building after an edit then takes about as long as linking:

| Edit in | `cmakeplus build` | after `ahead` |
|---|---|---|
| Arrow, `type.cc` | 3.5 s | 0.6 s |
| abseil, `cord_test.cc` | 3.0 s | 0.2 s |
| protobuf, `descriptor.cc` | 2.6 s | 0.2 s |

`editors/vscode` in the CMake+ repository is a small extension for Visual Studio Code that does this after
each pause of 0.3 s in typing. To install it, copy the folder to `~/.vscode/extensions/cmakeplus-ahead` and restart
the editor. The setting `cmakeplus.ahead` turns it off, which saves battery power: most of what is
compiled this way is thrown away at the next key press.

It works with Clang and CMake+ Clang on Linux and macOS, for sources that are not in a unity chunk and not
modules. Elsewhere it does nothing. Text of unsaved headers is not used. If you build before `ahead` is done,
the build compiles the file as usual.

## Changing a program while it runs

CMake+ has no way of its own to do this. On Windows, [Live++](https://liveplusplus.tech) (a commercial tool) can
put edited functions into a running program. Its
[documentation](https://liveplusplus.tech/docs/documentation.html) asks for some compiler and linker options. CMake+'s debug
builds with MSVC already use them (`/Z7`, `/DEBUG:FULL`, `/OPT:NOREF`, `/OPT:NOICF`) except one, which you add to the program:

```toml
[[target.game.when]]
cfg = 'toolchain = "msvc"'
link_options = ["/FUNCTIONPADMIN"]
```

Then start the Live++ agent in your program as its documentation shows. This page follows that documentation;
the combination has not been tried with CMake+ yet.

## Linking

On Linux, GCC and Clang link with the fastest linker that works: the lld of CMake+ Clang, then mold,
lld, gold and GNU ld (see [`[toolchain]`](manifest.md#toolchain)). Debug builds use split DWARF
(`debug_info = "split"`): most debug information stays in a `.dwo` file next to each object, so
the linker reads far less. Linking CMake+ itself (Debug, GCC) went from 0.9 s with GNU ld to
0.1 s with mold and split DWARF.

Links run side by side as long as memory allows: each counts with about three times the size
of the program it writes, and together they may use half of the machine's memory (or of the
container's limit). LTO links are
[limited further](manifest.md#link-time-optimization). At most two incremental links
of MSVC run at once: with more, `link.exe` often links in full instead. Where a project has 8 or more
programs, mold and lld link its tests with one thread each, because starting threads costs a small
link more than it gains.

## Debug information in release builds

Release builds contain line numbers and function names only (`debug_info = "lines"`), which is
enough for stack traces and profilers. Debuggers then show no variables. With CMake+ Clang on
Windows this compiles CMake+'s own code about 20% faster than full debug information does. To get
the variables back, or to leave debug information out completely:

```toml
[configs.release]
debug_info = "embedded"  # or "none"
```

MSVC has no such mode: there `lines` means full debug information, which costs it only about 5%.

## Component builds

In a large program, an edit in a library deep down relinks every executable and test above it.
A configuration can build its static libraries as shared libraries (DLLs on Windows) instead:

```toml
[configs.debug]
link_mode = "component"
```

After each shared library is linked, CMake+ records the symbols it exports, and the programs and
libraries that use it relink only when those change. An edit inside a function body relinks
that one library; adding or removing a function relinks its users too. Release builds are not
affected.

With `link_mode = "auto"`, CMake+ does this on Linux by itself when at least 8 programs use one
library, and leaves the libraries static otherwise. `cmakeplus import cmake` writes it for debug builds
of projects with that many programs. If some program does not link that way, or would not find
a symbol when it starts, CMake+ says so and keeps the libraries static until `cmakeplus clean`. In
abseil (221 programs), a build after an edit in `raw_logging.cc` went from 2.3 s to 0.1 s. An edit in a
test itself takes as long as before.

Shared libraries behave a little differently from static ones: each has its own copy of a
`static` variable in a header-only function, and global constructors run when the library is
loaded. Run your tests in this mode before relying on it.

On Windows no `__declspec(dllexport)` is needed: CMake+ reads the functions of each library from
its object files and exports them. Some code that links statically needs a change, though:

- A **variable** of one library that another uses directly (`extern int counter;`, or a static
  data member defined in a `.cpp` file) cannot be shared this way, and the link fails with error
  `E4103`, which names the variable. Put it behind a function that returns a reference to it; for a
  constant, define it in the header with `inline`.
- Every library must list the libraries it uses in `deps`, because a DLL is linked on its own.
- A library and a program need different names (`output_name`), because both write
  `bin/<name>.pdb`.

With `lto`, or with a static `runtime`, the setting does not work on Windows: static libraries stay
static, with a warning.

## Windows: Defender and Dev Drive

Real-time virus scanning can slow builds a lot. `cmakeplus doctor` says whether Defender
scans the project folder and whether it is on a Dev Drive, which Windows scans in a faster
mode.
