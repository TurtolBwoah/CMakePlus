# Precompiled headers

Most of a C++ build goes into reading the same headers again for every source file. A precompiled header is read once.
Windhover can pick and make them for you:

```toml
[defaults]
std_pch = true      # the standard library's headers
project_pch = true  # headers of your own that many files include
```

This is usually the largest gain for a full build. `wind import` turns both on. In a new project they are off, because they
can clash with some code. If a target stops compiling, turn them off for it:

```toml
[target.legacy]
std_pch = false
```

The rest of this page explains what each one does and where it needs care.

## Only the standard library

```toml
[defaults]
std_pch = true
```

precompiles the standard headers that your sources and your own headers include, with no
header to write. It is the largest single saving for most C++ projects: with it, full debug
builds of abseil, re2, leveldb and yaml-cpp took 28 to 58% less time than with CMake and the
same compiler. `wind import` writes it for you.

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
small libraries builds it once or twice, not once per target. On Windhover's own code this cut
a full debug build from 69 s to 51 s with Clang on Linux, and from 61 s to 41 s with MSVC.

Windhover keeps these precompiled headers in its [cache folder](caching.md#windhovers-own-cache), also in projects without a
`[cache]`. So a build after `wind clean`, or after deleting `out`, does not wait for them again: that takes
15% off abseil's full debug build with Clang and with GCC on Linux, and 5% off protobuf's. Clang and GCC write folder names into them, so
another checkout makes its own.

With `std_pch = true` in a target itself, check first that no source defines macros that should affect standard headers (such as
`_USE_MATH_DEFINES` or `NOMINMAX`) before including them: `wind check --std-pch` lists
them.

With GCC, Windhover also has the compiler instantiate the templates that the precompiled headers use while it
makes them (Clang does so by itself). Plain GCC repeats that in every source file: with this, full debug
builds of rocksdb, protobuf, abseil and bullet took 11 to 22% less time. Windhover builds a small GCC plugin for this in
`.windhover/toolchains` and tries it out once. Where it does not work (GCC 14.0 to 14.2, or a GCC without
plugins), builds go on as usual; `wind doctor` shows it under `pch plugin`.

On Windows, C++20 projects whose sources use `std::format` or `std::print` gain more. Microsoft's library makes
each source that formats anything compile some 560 functions behind it again. With `std_pch`, one generated file
compiles them (`windhover_format.cxx`, next to the precompiled header), and all programs and libraries link it.
Windhover's own release build took 18% less time with it with MSVC. Programs format as fast as before. With Clang only
builds without optimization do this (9% less time), since Clang makes faster programs when it sees that code in every source.
`std::format_to`, `std::wstring` formatting and formatting with a `std::locale` still compile in every source that uses them.

## Your own headers

```toml
[defaults]
std_pch = true
project_pch = true
```

also precompiles headers of the project itself, with nothing to write or maintain. Windhover reads the
sources, finds the headers that many of them include, and precompiles up to a few sets of those when
that clearly saves more than it costs. Targets with the same compile settings share them, also when their
`defines` differ in names that the headers do not test. Full debug
builds took 54% less time with it than with `std_pch` alone for rocksdb, and 40% less for protobuf. On
Windows it was 58% and 47% with MSVC, and 25% and 18% or more with Clang.
With Clang, each one adds to the precompiled standard headers instead of repeating them, so
small headers pay off too: about 10% less time for abseil, re2 and Windhover itself on Linux, and 14% for protobuf
on Windows (not with `conformance = false` before C++20). With other compilers Windhover
precompiles none in such projects.
`wind import` writes it for you. It needs `std_pch`, and a target can say
`project_pch = false`.

Unlike with `pch`, sources see nothing new:

- A source only uses a precompiled header if it includes every header in it anyway. So editing a
  header rebuilds the files that include it, and no others.
- A source is left out when it defines a macro that one of those headers reads, or includes them in
  another order where that matters, inside braces, or after a header that a build step writes. On Windows
  that includes the macros of `<windows.h>` and other system headers.
- A header that does not compile on its own is found during the build: Windhover goes on without
  precompiling it, and remembers that in `out/<config>/pch-unsafe.txt` until `wind clean`.

What it does not notice: a header of yours that behaves differently after a system header that it does not
include itself (on Linux and macOS), for example with `#ifdef PATH_MAX`. Set `project_pch = false` for
such a target.

The choice stays the same from build to build (`out/<config>/project-pch.txt`), so that editing does not
recompile files for a slightly better one. Sources join and leave as their includes change. `wind clean`
starts over. Unity builds and targets with `import_std` don't use it.

## A header that you write

A precompiled header (PCH) parses a set of headers once per target instead of once per
source file. It pays off when many sources include the same large headers.

```toml
[target.game]
type = "executable"
sources = ["src/**/*.cpp"]
pch = "src/pch.h"
```

Windhover builds the PCH once and force-includes it into every C++ file of the target, so
sources need no `#include "pch.h"`. Other targets with the same compile settings can share it
with `pch_reuse_from = "game"`.

Not sure what to put in it? `wind report --pch` ranks the headers each target includes
most (by measured parse time after a `--time-trace` build), and `wind pch game --apply`
writes the suggested header and sets `pch` for you.

## Sources used by several targets

Nothing to configure. When targets compile the same source with the same settings, such as a
`test_main.cpp` in every test program, or a static and a shared library of the same sources,
Windhover compiles it once and links the object into each. Different `defines`, `includes` or
options make it a compile of its own. On Linux, static and shared libraries use the same
settings by default.
