# Precompiled headers

Most of a C++ build goes into reading the same headers again for every source file. A precompiled header is read once.
Windhover can pick and make them for you:

```toml
[defaults]
std_pch = true      # the standard library's headers
project_pch = true  # headers of your own that many files include
```

This is usually the largest gain for a full build. `wind import` turns both on. In a new project they are off, because they
can clash with some code.

## How much it saves

Time saved on a full debug build:

| Setting | Project | Saved |
|---|---|---|
| `std_pch`, compared with CMake | abseil, re2, leveldb, yaml-cpp | 28 to 58% |
| `project_pch` on top of it, Linux | rocksdb | 54% |
| | protobuf | 40% |
| `project_pch` on top of it, Windows with MSVC | rocksdb | 58% |
| | protobuf | 47% |

Projects with small headers gain less from `project_pch`: about 10% for abseil and re2 with Clang on Linux. With other compilers
Windhover sees that it would not pay off there, and leaves it out.

## If a target stops compiling

Turn the setting off for that target:

```toml
[target.legacy]
std_pch = false
```

With `std_pch`, every source sees the standard headers of all the others. That rarely breaks code, but these can happen:

- A global function or variable of yours has the same name as one in the standard library, such as `y1`, or `count` with
  `using namespace std;`.
- A call such as `abs(x)` finds a better overload than before.
- A file lacks an `#include` and nobody notices. Build once without `std_pch` to find those.

## Only the standard library

`std_pch = true` precompiles the standard headers that your sources and your own headers include. Set it in `[defaults]` for all
targets, or in one target.

In `[defaults]` it skips what it can't help or could break:

- targets that have a `pch` of their own
- projects with fewer than four source files that would use it
- sources that define a macro the standard headers read, such as `_USE_MATH_DEFINES` or `_GLIBCXX_DEBUG`, themselves or in a
  header of yours

If you set it in a target itself, it does not skip those sources. Run `wind check --std-pch` first: it lists the macros that would no
longer reach the standard headers.

Macros that only silence warnings of Microsoft's headers, such as `_CRT_SECURE_NO_WARNINGS`, are fine. When one file of a target
defines one, it holds for the standard headers in the whole target.

Targets with the same compile settings share one precompiled header, so a project of many small libraries makes only one or two.
Include folders and your own defines don't count as different settings.
The headers are kept in the [cache folder](caching.md#windhovers-own-cache), also in projects without a `[cache]`. A
build after `wind clean` then doesn't make them again.

### Extra help for GCC

GCC repeats the templates that the precompiled headers use in every source file. Windhover makes it do that work once, with a small
plugin that it builds in `.windhover/toolchains`. Full debug builds of rocksdb, protobuf, abseil and bullet took 11 to 22% less
time with it. It does not work with GCC 14.0 to 14.2, or a GCC without plugins; builds then go on without it. `wind doctor`
shows it under `pch plugin`.

### `std::format` on Windows

With Microsoft's library, each source that uses `std::format` or `std::print` compiles some 560 functions behind it. In C++20 projects
with `std_pch`, one generated file (`windhover_format.cxx`) compiles them for everyone. Windhover's own release build took 18% less time that
way with MSVC, and the programs format as fast as before.

Clang does this only in builds without optimization, because it makes faster programs when it sees that code in every source.
`std::format_to`, `std::wstring` and formatting with a `std::locale` still compile in every source that uses them.

## Your own headers

`project_pch = true` also precompiles headers of the project itself. It needs `std_pch`. Windhover reads the sources, finds the headers that many of
them include, and precompiles up to a few sets of them when that clearly saves more than it costs. A target can say
`project_pch = false`.

Unlike with `std_pch`, sources see nothing new:

- A source uses a precompiled header only if it includes every header in it anyway. So editing a header rebuilds the
  files that include it, and no others.
- A source is left out if a precompiled header would mean something else for it: it defines a macro that one of the headers reads, includes
  them in another order where that matters, or includes them inside braces or after a header that a build step writes. On
  Windows that covers the macros of `<windows.h>` and other system headers too.
- If a header does not compile on its own, the build goes on without precompiling it. Windhover remembers that in
  `out/<config>/pch-unsafe.txt` until `wind clean`.

!!! warning "What it can't notice"
    On Linux and macOS: a header of yours that behaves differently after a system header that it does not include itself, for example with
    `#ifdef PATH_MAX`. Set `project_pch = false` for such a target.

The choice of headers stays the same from build to build, so that an edit does not recompile files for a slightly better one.
`wind clean` starts over. Unity builds and targets with `import_std` don't use `project_pch`.

## A header that you write

You can also write the precompiled header yourself:

```toml
[target.game]
type = "executable"
sources = ["src/**/*.cpp"]
pch = "src/pch.h"
```

Windhover includes it in every C++ file of the target, so sources need no `#include "pch.h"`. Other targets with the same
compile settings can share it with `pch_reuse_from = "game"`.

Not sure what to put in it? `wind report --pch` ranks the headers each target includes most, by measured time if the last build
used `--time-trace`. `wind pch game --apply` writes the suggested header and sets `pch` for you.
