# M6 implementation notes

### Fuzzing with real coverage (Doc 12 M6 hardening)

- Until now `KESTREL_FUZZ=ON` instrumented only the fuzz drivers, not the modules they call, so libFuzzer had almost no coverage feedback. The option now lives in the root CMakeLists and adds `-fsanitize=fuzzer-no-link,address,undefined` to every module (the cache fuzzer went from 370 to 2,891 covered edges).
- New target `fuzz_cache` (`tests/fuzz/cache_fuzz.cpp`): cache action results and manifests, remote ActionResult protobufs, depfiles, `/showIncludes`, cache spec files, sizes, cache URLs and graph.bin. The fuzzer appends graph.bin's checksum itself so the body reader is reached. Every entry format must round-trip.
- Found: toml++ 3.4.0's `is_non_ascii_horizontal_whitespace` reached `TOML_UNREACHABLE` for most non-ASCII characters outside strings (e.g. `name = "x" é`), which is undefined behaviour in a release build. Patched with the 3.5 version of the function (noted in `third_party/tomlplusplus/VERSION.txt`); regression case `invalid/33-non-ascii`.
- After the fix, 150 s × 4 workers of each fuzzer (manifest, cfg, pkg, ninja_deps, cache) found nothing more.

### Release packaging (Doc 12 M6, Doc 17 Q12)

- `cmake --install` gives the release layout: `bin/kestrel`, `bin/ninja` (installed from the root CMakeLists, because `third_party/ninja` is `EXCLUDE_FROM_ALL` and that drops its own install rules), `LICENSE`, `README.md`, and `licenses/` with the notices of ninja, BLAKE3 and toml++.
- `tools/package.py` strips, zips and hashes it. The zip is reproducible: sorted entries and a fixed timestamp. The version is read from the packaged `kestrel --version`. On Windows it also writes `kestrel.json` (scoop, with `checkver`/`autoupdate` against GitHub releases) and `winget/manifests/t/TurtolBwoah/Kestrel/<version>/` (manifest schema 1.6, a zip with a nested portable `kestrel.exe`). The templates are in `tools/packaging/`.
- winget's portable installs start `kestrel.exe` through a symlink, so `findNinja` now also looks next to the resolved path.
- `.github/workflows/release.yml`: on a `v*` tag, Windows and Linux packages go to a draft release (never published automatically). The manifests still have to be submitted to the scoop bucket and winget-pkgs by hand. Not run yet (Actions are blocked by billing).
- Test: ctest `integration.package` (layout, reproducibility, `.sha256`, the unzipped kestrel uses its own ninja directly and through a symlink, manifest contents).
- Still open in M6: the MSI/code signing question stays as Doc 17 Q12 decided (zip only); Linux packages beyond the zip (deb/rpm) are not planned.

### JSON Schema of format 1 (Doc 10 §10.1, Doc 11)

- `schemas/kestrel-1.schema.json` (draft-07, which Taplo supports): every table, key, type and enum the parser accepts, `x-` extension keys, and `=key` replacement lists in `[[when]]`. Keys reserved for later formats (`modules`, `pools`, `lto`...) are left out, so editors flag them.
- It is shipped in release zips (`schemas/`).
- Semantic rules (references, cfg syntax, path checks, E0108 combinations) stay in the parser; the schema is for completion and early feedback only.
- ctest `manifest.schema`: valid conformance cases and the repository's manifests pass; invalid cases whose errors are only E0101/E0102/E0103 fail; the parser's key lists (`k*Keys` in manifest.cpp) and the schema's property names must be the same set. A new key fails the test until the schema has it.

### `std_pch = true` (Doc 18 L6, roadmap M5)

- A target with `std_pch = true` gets a precompiled header made of the standard library headers its C++ sources include (`#include <vector>` etc., C++23 list, `<cxxx>` included, `<xxx.h>` not). It uses the `pch` machinery: the generated `kestrel_pch.hxx` lists the headers, a `PCH std (<target>)` step builds it, and every C++ compile force-includes it. No source changes. `pch_reuse_from` can name a `std_pch` target.
- The header set is scanned when the graph is planned (adding or removing a source, or a manifest edit). A standard include added to an existing file later only misses the speedup until the next plan; the file still includes what it uses.
- Deviation from Doc 18: the PCH is per project build folder, not shared machine-wide per toolchain and flags (PCHs are path-bound; the own cache stores them per machine, see "M6 progress").
- Shared std PCH (found with the flame graph of Kestrel's own build, where 26 per-target std PCHs took 37 s of 3m49s of compile work): targets with `std_pch` whose PCH compile command is the same, apart from include folders and defines that are not reserved names (not `_X`/`__x`, not `NDEBUG`), share one PCH of the union of their headers in `out/<cfg>/pch/std-<key>/`. The PCH is compiled without include folders and with only the reserved defines; GCC (`-Winvalid-pch` shows `!`) and Clang accept the extra `-I`/`-D` of each user. A target whose include folders contain a file named like one of its standard headers keeps its own PCH. Union headers are force-included into every user, so a source may compile without including a standard header it uses (it still fails without `std_pch`). The step is "PCH std (<first user> +N)".
- `std_pch` is allowed in `[[when]]` blocks (scalar, E0420 on conflict; E0425 also checks the blocks).
- Kestrel's own `kestrel.toml` sets `std_pch = true` on every module and test: Clang 18 + libc++, debug, -j4: full build 69.6 s → 50.6 s, compile work 4m16s → 3m00s.
- `std_pch` with `pch` or `pch_reuse_from` is E0425; inside `[[when]]` it is E0004 like `pch`.
- `kestrel check --std-pch` lists `#define`, `#undef` and `#pragma pack` lines that come before a source's last standard include (e.g. `_USE_MATH_DEFINES` before `<cmath>`, `NOMINMAX`), which the force-included header would bypass. It exits 1 when it finds any. It reads directives only; `#if` is not evaluated.
- `[defaults] std_pch = true` turns it on for every target without `pch`, `pch_reuse_from`, `import_std` or its own `std_pch`. It skips sources that define or undefine a macro the standard headers read (`definesLibraryMacro`), themselves or through a project header, and projects with fewer than 4 C++ sources. It is not on by default: the extra declarations can clash with global names, or change an overload.
- The scan follows includes into headers in the project's include folders. `<execution>` (libstdc++ then needs TBB) and `<strstream>` are never precompiled, and every line of the wrapper is guarded by `__has_include`, since `#if` is not evaluated.
- With Clang 11 or later every PCH is built with `-fpch-instantiate-templates`, as CMake does. Measured with Kestrel Clang 23, debug, CPU time of 20 compiles that use the PCH: headers of project headers and this flag together -28% (abseil) and -25% (re2).
- Identical compiles are shared: a source that several targets compile with the same command (apart from the object's name) and the same generated headers gets one action; the object lives in the first target's folder. `import cmake` drops CMake's automatic `<target>_EXPORTS` define when no file mentions it, so a static and a shared library of the same sources share their objects on Linux (rocksdb: 693 compiles became 359).
- Tests: `tests/unit/model/std_headers_test.cpp`, `features_test.py test_std_pch`, conformance `valid/21` and `invalid/34-std-pch-errors`.
- Linux GCC 13, Debug, -j4: a generated target of 41 files that each include 10 common standard headers (`<format>`, `<ranges>`, `<map>`...) builds clean in 12.5–13.1 s with `std_pch`, against 16.0–16.8 s without (about 22% less). Compile time that is template instantiation, not parsing, stays.

### `import_std = true` (Doc 18 L7)

- A target with `import_std = true` may `import std;` in its C++ sources. kestrel builds the standard library module itself and passes it to every C++ compile of the target. Needs `cxx_std = "c++23"` or later (E0426).
- One module per distinct flag set: the key is the module's compile command (target flags without include folders and warnings). Targets with the same flags share `out/<cfg>/std/<key>/std.pcm|.ifc` and its object. On Linux it is always position-independent, so libraries and programs share it. The object holds the module initializer, so it is linked into, or archived with, every target that uses it.
- GCC 15+ and Clang with libstdc++ 15+: `bits/std.cc`; Clang with `-stdlib=libc++` in `compile_options`: libc++'s `std.cppm`. Both are found through `-print-file-name=libstdc++.modules.json` (or `libc++.modules.json`), run with the target's `compile_options`, which can choose another library. One step writes object and BMI (`-fmodule-output=`); importers get `-fmodule-file=std=<bmi>`. GCC reads and writes BMIs where a map file says (`-fmodule-mapper=`).
- MSVC: `%VCToolsInstallDir%\modules\std.ixx`, built with `/interface /ifcOutput`; importers get `/reference std=<ifc>`. clang-cl 20+ builds the same `std.ixx` with Clang's options.
- The module step is a `Pch`-kind action: cached like a precompiled header with Clang, never with MSVC, not in `compile_commands.json`. Importers list the BMI as an input, so a rebuilt module recompiles them, and with the own cache its content is part of their key.
- Deviation from Doc 18: per project build folder, not shared machine-wide. `std.compat` is not provided.
- Tests: `features_test.py test_import_std` (shared module, program output, no-op, an edit does not rebuild the module; every compiler found that has the module), conformance `valid/21` and `invalid/34`.

### C++20 modules (D7, Doc 5 §5.3)

- **No scan steps, no dyndep.** `model/modules.cpp` reads the module declaration and the imports of each source in-process while planning. C++20 makes that possible without a preprocessor: both stand on lines of their own and cannot come from macros. `#if` is not evaluated, so the imports of all branches count. That can only add edges; a missed import fails to compile, because compilers get the modules by name, and never builds with an old BMI.
- Only targets with module files, or that depend on a target with module files, are read, so other projects pay nothing. The scan of every such source is stored in the graph. When the pre-pass sees that one changed, `kestrel build` scans it again and replans if its module lines differ (`modulesOutdated`).
- One step writes the object and the BMI, as two outputs that each keep their mtime when their bytes stay the same. An importer gets the BMIs of all its direct and indirect imports as options and as inputs.
- **Comment edits** in an interface are cut off in the pre-pass with GCC and Clang. A Clang importer takes debug line numbers from the text of the interface's source, so with a kept BMI and a changed source they were silently wrong. `-Xclang -fmodules-embed-all-files` (Clang 17+) puts the text into the BMI: 10% larger, about 0.1 s more per interface. Not with MSVC and clang-cl before 21: there an interface's BMI and every importer's object hold the source's SHA-256, which would have to follow (`checksums.hpp`). In an `.ifc` it stands as 32 raw bytes in the table `.msvc.trait.file-hash` (file, SHA-256, 3), also in the `.ifc` of a module that imports it; `.msvc.trait.file-boundary` (file, 0, lines + 1) has the line count; bytes 4 to 35 are the SHA-256 of everything after them.
- GCC gets a map file per compile, next to the object. Clang and MSVC take the BMIs on the command line, which on Windows is too long from some 300 imported modules on (`shortcut:` in `detail/clang_modules.hpp`).
- Not supported: header units, modules in generated sources, `std.compat`. Sources that take part in modules use no precompiled header and are not put into unity chunks.
- GCC 13 loses some exported names, so the tests start at GCC 14.
- Tests: `modules_test.cpp` (the scanner), `features_test.py test_modules`, and the rebuild oracle with `--modules` (`oracle.modules`, `oracle.modules.clang` or `.clang-cl`).

### Portable cache keys: `[cache] portable` (Doc 7 §7.6, spike S6 Linux part)

- Spike S6, Linux half: the same sources in `/tmp/s6/a/checkout-one` and `/tmp/s6/b/other/path`, built with `-g -ffile-prefix-map=<root>=.`, give bitwise-identical objects and executables with GCC 13 and Clang 18. `__FILE__` becomes `./src/m.cpp` (GCC) or `src/m.cpp` (Clang). The depfiles still name absolute paths. The MSVC half is below.
- `portable = true|false` in `[cache]` (kestrel backend only, else E0110). The default is on when `remote` is set, because a CI-filled remote is useless to checkouts at other paths. With GCC/Clang:
  - every compile gets `-ffile-prefix-map=<root>=.`;
  - action identities replace the root with `$SRC` in argv, response files, environment and paths, and response files are named by their mapped content;
  - the wrapper (`__cache --portable`) records dependency paths with `$SRC` and stores depfiles with `$SRC`, then writes them back with the local root on restore, so Ninja's deps log names this checkout's headers.
- clang-cl: an explicit `portable = true` is E3006 (Doc 7: refuse, never fall back silently). A remote without `portable` gives warning W0302 and keeps absolute keys.
- Paths outside the root (system headers, vcpkg's installed tree, the compiler) stay absolute. Two machines share entries only when those match too, which is the usual case for CI images and developer machines set up the same way. Named roots for `$VCPKG` etc. are not done yet.
- Debugging: the debug info names sources relative to the build's working folder (the project root), so gdb/lldb find them when started from the root (or with `directory`/`settings set target.source-map`).
- `kestrel explain --cache` counts the steps per cache policy (cached by sources and headers, cached by declared inputs, or not cached and why: PCH/module, `/Zi`, incremental link, step kind), says whether keys are portable, and lists the absolute paths outside the project root that the keys contain (compiler, system and package folders), with how many steps name each. `kestrel explain <file>` adds the same per step (`cache:`, `key:`, `machine:`).
- Tests: `fp_test` (mapRoot), `objects_test`, `features_test.py test_own_cache_portable` (also `explain --cache`) (two checkouts at different paths: 5 of 5 hits, identical program, a header edit in the second checkout still rebuilds; with `portable = false` nothing is shared), `test_pch_elsewhere`, `test_warm`, conformance `valid/23` and `invalid/31`.

MSVC (spike S6, cl 19.44 and 19.52 on GitHub's Windows machines; code in `exec/objects.hpp`):

- `/pathmap` does nothing without `/experimental:deterministic`. `/d1trimfile:<root>/` alone makes `__FILE__` and the source names in the debug info relative. What still differs between two folders: the object's own path (`S_OBJNAME`), build info strings (command line, working folder) and `.chks64`, none of which matters to a debugger.
- link.exe has no way to say where the sources are (lld-link's `/pdbsourcepath`), so objects on the disk have absolute names again: a longer string table is put at the end of the section, and the section at the end of the file. The cache keeps the relative form. A link therefore sees other bytes in every folder, and is not shared (debug links are incremental and never were).
- A `.pch` of the project's own headers cannot be used in another folder: `#pragma once` goes by path, so headers are read twice (C2011). Each folder makes its own when it first compiles something. The header's object and what is compiled with it do fit other folders, after four changes: the symbol that makes the linker take the header's object out of a library is named after the object's path (LNK2011 in another folder; without it, `/Yl-`, the object stays in the library and the debug info is lost) and gets another name; the type signature, which is new in every build, becomes a part of the header's key (LNK4206 and no debug info otherwise); the first type record, which names the header's object by absolute path, gets this folder's; and so does the object's own name (`S_OBJNAME`), by which the linker finds the header's object in a library (LNK4206 again).
- With portable keys, what uses an MSVC precompiled header is therefore keyed by what the header was built from, as with GCC and Clang. The result of its step is stored twice: complete for this folder, and without the `.pch` for all.
- cl's messages and `/showIncludes` lists are stored with `$SRC` for the root.
- The sampling verifier compares code, data, relocations and symbols, and leaves out debug info: an object made elsewhere names that folder there.

### Own cache: precompiled headers

- GCC/Clang PCH steps are cached by the own cache. A `.gch`/`.pch` embeds absolute paths, so with portable keys its entry also depends on the project folder, and the file never goes to the remote.
- MSVC and clang-cl `/Yc` steps are cached too (local store only), the `.pch` and its `.obj` as one entry. What uses such a PCH is keyed by the `.pch`'s bytes, unlike with GCC and Clang. Measured with cl 19.4x on GitHub's windows-2022:
  - A restored `.pch` works after a delete, with every header rewritten, and on another machine with the same image; the objects made with it are byte-identical (with `/Brepro`).
  - Two builds of one PCH had different bytes in every run. Without `/Brepro` (Debug's default) they also have different type signatures: objects made with one build and linked with the other's `.obj` lose their debug info (LNK4206). Keying by source would allow exactly that after the PCH's entry was evicted.
  - With `/Brepro` the objects and the PCH's `.obj` are equal between builds; only a few stray bytes of the `.pch` differ. clang-cl's PCH is byte-reproducible with `-fno-pch-timestamp`.
  - Without portable keys only. With them see above; the `.pch` never goes to a remote.
- A PCH's bytes differ from build to build, so the steps that use one are keyed by what it was built from: the key of its own step, kept in `<pch>.key` with the file's size and mtime. They therefore hit in other checkouts and after a rebuild of the PCH, although the PCH itself does not.
- The remote and the local store also keep that key without the file. The restore phase builds a PCH itself when it finds its key there, because everything that uses the PCH is then probably cached.
- PCH wrappers and unity chunks include files by absolute path. For portable keys their content is hashed with the root as `$SRC`; the shared `std_pch` folder name is made the same way.
- Clang PCHs are made with `-Xclang -fno-pch-timestamp`. Without it, a header rewritten with the same content (a branch switch and back) made every later compile fail with "file has been modified since the precompiled header was built".

### Per-header cost: `build --time-trace`

- `build --time-trace` (Doc 4 §4.B.6 "optional per-TU header cost"): Clang adds `-ftime-trace`, clang-cl `/clang:-ftime-trace`; each compile writes `<object stem>.json`. GCC and MSVC get a warning and no flag (GCC has no per-header trace; MSVC `/d1reportTime` prints to stdout and is undocumented). The setting is sticky per config (`.kestrel/<config>/time-trace`, part of the graph key) so `report` and plain builds do not re-plan without it; `--time-trace=off` turns it off. While it is on, the own cache and `[cache]` launchers are off (Doc 4: "opt-in, not cached"; the .json is a side output and timings should be real compiles).
- `report` adds "Most expensive headers": inclusive time per header summed over traced compiles, compile count and average (like ClangBuildAnalyzer's list). Headers are named relative to the root, else after the last `/include/`. The flame graph puts each traced file's includes above it, nested as included, plus a `(codegen)` frame for the backend, in a yellow palette; trace times are scaled to the step's wall time. Flame graph widths are now microseconds. Only actions whose command line has `-ftime-trace` are read, so stale .json files are ignored after `--time-trace=off`.

### Error index: `kestrel explain <code>` (Doc 12 M6 error message review)

- Every diagnostic code has an entry in `src/diag/codes.cpp` (title and a few lines on what it means and how to fix it), shown by `kestrel explain E0101` (no project needed, case-insensitive). After a run that reported an indexed error, kestrel ends with "For more about this error, run `kestrel explain <code>`." (the first such code), like rustc.
- `tools/check_codes.py` (ctest `diag.codes`) fails when a code used in src/ (`"E0101"` or `[E0101]` in a string) has no entry, or an entry is unused. Writing the index found E0606 (generator produced no output), which was only in a message string.
- Generated headers: a compile's dependency under the build folder no longer blocks storing it in the own cache because of a fresh mtime (the 100 ms "changed during the compile" guard is for user edits; Ninja orders generated files before their readers and E2101 catches the rest). A first build now stores compiles that include generated headers.
- The features tests set `KESTREL_CACHE_VERIFY=0` (the verifier's default 1% made tests that count runs flaky).

### Shared template instantiations: `kestrel templates` (Doc 19 P9)

- Candidates come from the `InstantiateFunction` events of a traced build. `InstantiateClass` time is ignored: `extern template` never saves instantiating a class definition. Function templates need a signature, which the trace lacks, so it comes from the objects' weak symbols (`nm -C`); clang-cl builds therefore get class templates only.
- Left out: names other files cannot spell (lambdas, unnamed namespaces), library internals (`__x`, `_X`), std class templates without a project type and all std function templates ([namespace.std] forbids both).
- Deviation from Doc 19: no generated header. Every user would have to include it, or it would be force-included with all its types into every file. Instead the `extern template` lines go at the end of the project header through which most of the repeats come (ties: the header with the fewest includers), so files that use the template see them without any change.
- The compiler decides what works: each header is compiled alone (`-fsyntax-only`) with `template <decl>;` lines, dropping the lines that errors lead to until it is clean. This rejects, for example, `std::vector` of a move-only type.
- A header qualifies only if every program that includes it links the target that gets the instantiations; else the link would fail. On Windows, a DLL's headers qualify only when just its own files include them (no exports).
- `--apply` measures before it edits: 6 affected files, evenly spaced by compile time, with and without the edit at the same time (same machine load), best of 3, headers swapped with `-ivfsoverlay`. Comparing the traced times of two builds was tried first and reported 17% less for Kestrel itself, where this measurement finds nothing: the two builds ran under different load.
- Results (Clang 23, 4 cores): a 14-file demo with a heavy class template and a function template takes 26% less compiler CPU in debug and 44% less in release (full rebuilds, 2 runs each). Kestrel itself (75 files share `diag::Error` containers): no measurable gain, nothing changed.
