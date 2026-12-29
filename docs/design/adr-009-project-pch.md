# ADR-009: Precompiled headers picked from the project's own headers

- **Status:** accepted
- **Date:** 2026-12-26
- **Decision tag:** none (Doc 18 L6, follow-up of `std_pch`)

## Context

With `std_pch` and shared compiles, what is left of a full build of a larger project is mostly
the parsing of its own headers, again for every source: about 80% of the compile time of rocksdb.
A hand-written `pch` or a unity build removes that, but both change what a source sees (hidden
missing includes, clashing names, more rebuilding after a header edit) and both need work per
project. `import cmake` has to produce something fast that is also safe without review.

## Decision

`project_pch = true` lets Windhover pick the headers (`src/model/project_pch.cpp`):

1. A small scanner reads the preprocessor lines of every source and of the headers it reaches.
2. Candidates are the sets of headers that all sources including some header have in common.
   A greedy search takes the candidate that saves the most, measured in bytes of code read,
   until the next one would save too little.
3. A source uses one only if that cannot change its meaning: it includes every header of it for
   certain, and each header sees the same macros in both orders. Where the scanner cannot tell,
   the source stays out. Headers written by build steps count as defining anything.
   On Windows, `<windows.h>` and other system headers define thousands of macros, so they are
   scanned too. Each counts as one file that may define and read whatever any file does that it
   could include. One that costs enough can be precompiled itself.
4. The choice is kept in `out/<config>/project-pch.txt`. Later plans only repair it. An edit that
   changes an `#include` or a macro line of a scanned file plans again before the build.
5. If a precompiled header, or a source that uses one, fails on its first compile, the vendored
   Ninja reports it as deferred; the source is noted in `out/<config>/pch-unsafe.txt` and compiled
   without.

6. With Clang on Linux and macOS, a precompiled header adds to another one instead of holding the standard headers
   itself: to the biggest one already chosen whose headers it includes too, else to the `std_pch` one. For
   abseil that costs 0.16 s instead of 1.1 s, so small headers are worth precompiling as well, and the search
   accepts candidates that save about a tenth as much. GCC cannot do this, and for MSVC it is not done yet.
   With clang-cl the added ones are made with `-emit-pch`, because of a header that `/Yc` adds to another Clang
   forgets `#pragma once`. Without `/permissive-` before C++20, templates are parsed late, and Clang 23 crashes
   when both hold some: there each one stands alone. Protobuf's debug build on Windows went from 25.7 to 22.1 s.

7. GCC notes the function templates that a precompiled header uses, and every source that reads it instantiates
   all of them again: 0.08 s of each 1 s compile in protobuf, and a quarter of all compile time in rocksdb. A plugin
   (`src/toolchain/gcc/pch_plugin.cpp`) lets a pragma at the end of the generated headers call GCC's own
   `instantiate_pending_templates()`, as `-fpch-instantiate-templates` does with Clang. It needs no GCC headers, and is
   only used after it worked on a small header with the compiler at hand (GCC 14.0 to 14.2 crash; 9, 11 to 13, 14.3, 15
   and 16 work). Headers named by `pch` do not get the pragma: they may use types that only the sources complete.

8. Targets share one although their defines differ, when no header in it reads those. For Apache Arrow with GCC 13
   that means three instead of six, each with more sources, and 9% less time for a full debug build. It takes two things:
   - Outside Windows the scan does not cover system headers. When defines differ, the system headers that the project
     headers include are read to see whether they name one (`Chooser::macrosOfMissing()`).
   - GCC refuses a precompiled header when a name it has read, even in lines it skipped, is a macro on the command
     line now (`ARROW_EXPORTING` in the Windows part of `visibility.h`). Those defines go into a header that is
     included right after the precompiled one (`PchOptions::defines`).

9. Writing one costs GCC three times as much as reading the headers, so the search asks more of each there. For
   abseil that means one instead of two: the same time, 10% less CPU.

## Alternatives considered

- **One precompiled header per target with all common headers.** Simple, but targets rarely share
  one set: rocksdb needs nine, over two libraries.
- **Asking the compiler for the includes (`-M`, or the dependency log of the last build).** Exact,
  but the first build would not gain, and dependency lists do not say in which order or under
  which macros a header was read.
- **Treating system headers on Windows as unknown.** That was the first version: one `<windows.h>` in a
  common header (rocksdb's `port.h`) kept most sources out.
- **Clang modules or header units.** They isolate macros by design, but most existing headers do
  not build as modules unchanged, and support differs between the three compilers.

## Consequences

- The scan costs 0.02 s for abseil's 400 files, up to 0.1 s for protobuf and 0.2 s for rocksdb's 900, on plans only, not on no-op builds or
  ordinary edits. A clean build from the cache plans again, so there it counts.
  So does writing the precompiled headers back. GCC's are the largest: 2 GB for rocksdb, whose cached build takes
  5.9 s instead of 1.5 s. Writing them in the background gained 3 to 12% on Windows, too little for the ordering it needs.
- On Windows a source counts 200 KB of code as the cost of using a header of the project's: with ones that save less,
  abseil and protobuf built 1 to 4% slower.
- A source with an error is compiled twice, with the header and without it, so that the header is
  never the reason of an error.
- On Windows the scan also reads the system headers. What it read there is kept for all projects in `scans` in the
  user cache folder (`src/model/scan_cache.cpp`), with the macros that each header asked about. With them in
  memory a whole plan takes 0.2 s for re2 and 0.5 to 0.8 s for protobuf and abseil; the first one
  after a boot reads them from disk, 5 to 7 s more on GitHub's runner.
- On Linux and macOS a header that tests a macro of a system header which it does not include itself
  can be read differently. The guide says so.
- Comment-only edits still compile nothing. Clang checks the size of a precompiled header's
  inputs and GCC their content, so Windhover remakes that header before the next compile and
  keeps its modification time. MSVC does not look at the headers again, but takes their checksums for debug info from
  the precompiled header, so Windhover writes the new ones there as it does in objects (`src/exec/checksums.cpp`).
- Revisit when: the greedy choice is clearly worse than a hand-picked `pch` on a real project, or
  header units work across the three compilers.
