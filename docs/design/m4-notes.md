# M4 implementation notes

### clang-cl (Doc 12 M4, Doc 8 §8.3)

- `[toolchain] prefer = ["clang-cl"]`, or `WINDHOVER_TOOLCHAIN=clang-cl` for one shell or CI job (a comma-separated list also works; it replaces `prefer`).
- Discovery: the MSVC environment first (developer prompt or vswhere + vcvarsall, as for MSVC), then `clang-cl.exe` on that environment's PATH (vcvars adds Visual Studio's bundled LLVM), on our PATH, or in `%ProgramFiles%\LLVM\bin`. `lld-link.exe` and `llvm-lib.exe` next to it are used when present, else `link.exe` and `lib.exe`. `clang-cl --version` gives the version; results are cached in `.windhover/toolchains/clang-cl.txt` with file stamps and the MSVC fingerprint.
- Options: the MSVC mapping, except no `/Zc:preprocessor` (clang already conforms), no `/RTC1` (ignored by clang-cl), `/Ob2` instead of `/Ob3`, and `warnings = "max"` as `/W4 -Wextra` (clang-cl's `/Wall` is `-Weverything`). The `/showIncludes` prefix is always English.
- Incremental links of link.exe get `last_function.obj`, which the planner writes: one unused function in a section behind all other code. link.exe (seen with VS 2022 and 2026) books the free space of `.pdata` on the entry of the function with the highest address, and can add the space of objects that it replaces. When that function's own object changes later, link.exe clears the booked size from that entry's place on. This can reach over `.idata`, `.tls` and `.reloc`, and the link then fails with `LNK1136: invalid or corrupt file` on its own output. A last function that never changes keeps this from happening.
- lld-link has no incremental linking: Debug links use `/INCREMENTAL:NO /OPT:NOREF /OPT:NOICF` and declare no `.ilk`.
- vcpkg ports still build with `cl.exe` and the same toolset (same ABI), so the package set is shared with MSVC configs; `.lib` compatibility checks run as for MSVC.
- Not yet: a clang-cl run on real Windows (CI job added, blocked by billing); the lld-link-by-default-for-MSVC probe (Doc 18 L3).

### Benchmark harness (Doc 13)

- `bench/harness/bench.py` + `scenarios.toml` + `gen_synthetic.py`; results in `bench/results/<version>/`, summary in `bench/measurements.md`. ctest `bench.smoke` runs it on a tiny project.
- Deviations: wall clock only (no ETW/Job Object CPU, memory or I/O yet); the CMake build step is `ninja -C` (not `cmake --build`); the synthetic project stands in for the Doc 13 §13.6 projects until they are ported.
- Found and fixed with it: the no-op path read `.ninja_deps` twice and rewrote `inputs.sig` (with fsync) on every build. Now the pre-pass stats the recorded files first and loads the deps log only when one changed, and signatures are recorded only when `.ninja_log` grew.
- Doc 19 P10: file checks go through `NtQueryInformationByName` on Windows (one call, no open; a handle is the fallback for symbolic links and unusual paths), and the pre-pass, the up-to-date check and the response-file check use several threads (`platform::forEachRange`). The shadow candidates (one line per source, header and earlier include folder; 25 MB of a 2,001-source project's `inputs.sig`) moved to `out/<cfg>/shadows.sig`, read only when a watched folder changed. `inputs.sig` ends with that file's hash: a missing, damaged or newer shadow file is recomputed from `.ninja_deps`, and an `inputs.sig` without the last line counts as absent.
- Fixed with it: a header found through a folder that lies inside another searched folder (`-Ia -Ia/inc`) was taken to be named from the outer one, so a new `a/value.h` did not rebuild what had read `a/inc/value.h`, and the own cache returned the old object. Both now consider every folder that holds the header (cache schema `windhover-cache-3`).

### Visual Studio Open Folder files (Doc 4 §4.C.6, Doc 17 Q6, spike S10; roadmap M5, done early)

- `wind ide vs` writes `.vs/tasks.vs.json` (Build and Clean bound to the first config, plus build/clean/test tasks per config), `.vs/launch.vs.json` (one F5 entry per program and test per config) and `CppProperties.json` (IntelliSense include folders and defines per config: the union over the config's compiles).
- On request only: `CppProperties.json` lands in the project root, and generating it on every build would surprise people.
- Not yet: spike S10 itself (VS 2022 on Windows: do F5, breakpoints and IntelliSense work?). Not tried on Windows.
