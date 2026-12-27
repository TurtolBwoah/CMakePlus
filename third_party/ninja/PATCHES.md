# Local changes to the vendored Ninja

CMake+ ships its own Ninja (Doc 19 P4), so it carries a few patches on top of
the upstream release named in `VERSION`. `tools/vendor_ninja.py` fetches a
clean copy: re-apply these after updating.

1. `src/build.cc` (`Builder::FinishCommand`): record header deps only for an
   edge's first output. Ninja reads them back only from there; split-DWARF
   compiles (Doc 19 P2) have a `.dwo` second output.
2. `src/graph.cc`, `src/graph.h`, `src/ninja.cc`: mtime overrides for
   pre-compile cutoff (Doc 19 P3). `$builddir/.ninja_mtimes` lists files
   whose edit changed only comments; while a file's real mtime is the one
   listed, Ninja sees the mtime its dependents were built against.
3. `src/build.cc` (`RealCommandRunner`): `preserve = 1` on an edge keeps the
   mtime of each explicit output whose bytes the command did not change
   (Doc 19 P4b), replacing the `cmakeplus __preserve-mtime` wrapper process
   on POSIX.
4. `src/subprocess-posix.cc`: commands that are plain words (single quotes
   and backslash escapes only) are spawned directly with `posix_spawnp`
   instead of through `/bin/sh -c` (Doc 19 P4c); anything else, or a spawn
   failure, still goes through the shell.
5. `src/build.cc` (`Plan::ComputeCriticalPath`), `src/build.h`: critical-path
   scheduling weighs each edge by its duration in `.ninja_log` (Doc 19 P7)
   instead of 1, so the longest chain (a big translation unit, then its
   link) starts first. Edges with no record yet weigh the mean of the
   recorded ones. Without any record (a first build), a compile weighs the
   size of its sources, and of the sources they include, plus 10 kB
   (`FirstBuildWeight`), so big ones start first.
6. `src/deps_log.cc` (`DepsLog::Load`): records are checked before use (size,
   output and dependency ids in range, no empty or repeated path). Upstream
   only `assert`s these, so a `.ninja_deps` with a damaged tail (crash, full
   disk) made a release Ninja index past its node table and crash; now the
   log is truncated at the first bad record, as for a short read.
7. `src/ninja.cc` (`WaitAtGate`): `CMAKEPLUS_NINJA_GATE=<fd>` (on Windows an
   inherited handle) makes
   Ninja load the manifest and its logs, then wait for a byte on that pipe
   before it looks at any file. `cmakeplus` starts Ninja as soon as it knows
   that an input changed and opens the gate when its own checks are done; a
   pipe closed without a byte means there is nothing to do. The mtime
   overrides of patch 2 are loaded after the gate, and a log that has to be
   rewritten waits for it too: Windows cannot replace a file that `cmakeplus`
   is reading.
8. `src/ninja.cc` (`NinjaMain::StatAllNodes`), POSIX only: a build of the
   default targets stats all files up front on several threads. Not under
   `-d stats`, whose counters are not thread-safe.
9. `src/build.cc` (`RealCommandRunner::StartCommand`), POSIX only:
   `remove_first = 1` on an edge deletes its explicit outputs before the
   command starts, replacing `rm -f <out> && ar ...` and its shell.
10. `src/graph.h`, `src/graph.cc` (`Edge::weight`): an edge with
    `link_memory = <MiB>` counts against its pool's depth with the memory it
    may need, three times the size of its outputs (of its inputs when there is
    no output yet) and at least that number, instead of 1. The `link` pool's
    depth is then a memory budget: many small links run side by side, huge
    ones do not.
11. `src/build.cc` (`RealCommandRunner::StartCommand`): `wrapper = <prefix>` on
   an edge names the start of its command that is only needed when an output
   exists already (`__preserve-mtime`, `__remove-first` on Windows). When none
   does, as in a build from scratch, Ninja starts the rest directly. The log
   still records the whole command, so this never causes a rebuild.
12. `src/build.cc`, `src/build.h` (`Builder::DeferUnityFailure`): with
    `CMAKEPLUS_UNITY_RETRY` in the environment, a failed edge with `unity = 1`
    (a unity chunk, or a link of some) whose output was never built writes its errors to `<output>.unity-failed`
    instead of the terminal and does not stop the build. `cmakeplus` then
    compiles the sources named there on their own. `unity = pch` (a `project_pch` precompiled header or a
    source that uses one) does the same if the output was never built, whatever changed since.
13. `src/build.cc` (`RealCommandRunner`), Windows only: with `preserve = 1` or
    `remove_first = 1` next to `wrapper` (patch 11), Ninja does the wrapper's
    work itself when outputs exist and starts the tool directly: it deletes
    the outputs first, or keeps the mtime of an object that is the same but
    for the time in its COFF header. An object written in the current second
    still goes through the wrapper, which waits for the next one (link.exe
    compares whole seconds).
14. `src/thin_archive.cc`, `src/build.cc` (`RealCommandRunner::StartCommand`),
    Linux only: `thin_archive = 1` says that the command is `gcc-ar qcsDT` or
    `llvm-ar qcsD --thin` on the explicit inputs. Up to 256 of them, Ninja
    writes the same bytes itself, which takes less time than starting ar. The
    command still runs for what the code does not know (LTO, symbol versions).
    `cmakeplus` compiles the file too, for `restoreFromCache`.
15. `src/coff_library.cc`, `src/build.cc`, Windows only: `coff_library = 1` is
    the same for `lib.exe` and `llvm-lib`, up to 32 MB of objects. The library
    has their content, order, index and dates (of `lib.exe`), but names its
    members by the paths on the build line.
16. `src/build.cc` (`RealCommandRunner::WaitForCommand`), POSIX only:
    `dwo_link = 1` makes the implicit outputs (`.dwo`) hard links to the object,
    which then holds its split debug information itself. GCC otherwise runs
    `objcopy` twice per compile to take it out.
17. `src/ninja.cc` (`ReadBuildLogEarly`): with the gate of patch 7, the build log
    is read on another thread while the manifest is parsed.
18. `src/deps_log.cc` (`DepsLog::Load`): counts the offset instead of calling
    `ftell` per record, which is a system call. `src/manifest_parser.cc` moves
    the parsed paths instead of copying them. `src/eval_env.cc`: `preserve` and
    `dwo_link` are allowed in rules, so that not every edge has to repeat them.
19. `src/build.cc`: includes `<unistd.h>` for `unlink` and `link` (macOS).
20. `src/build.cc`, `src/build.h` (`Builder::FindBatch`, `RealCommandRunner::StartBatch`), used with MSVC:
    `batch = 1` says that the command, after its `wrapper`, ends in `/c <source> /Fo<object>` and that `cl` runs it. While
    many edges are ready, up to four with the same flags and without an output run as one `cl`, which
    takes 4 to 7% less time than four. It writes the objects to `<builddir>/batch<n>/`, and Ninja moves them to
    their places and splits the output at the names of the sources. If anything fails, the sources that
    are not done run on their own. The log has each edge's share of the time.
