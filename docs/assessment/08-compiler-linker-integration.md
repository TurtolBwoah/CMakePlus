# 8. Compiler and Linker Integration Design

## 8.1 Toolchain discovery (Windows)

**Order of resolution** (the first match wins; the result is cached by fingerprint):

1. An explicit `[toolchain]` in the manifest or `--toolchain=<file>` (a toolchain file, Doc 10 §10.7).
2. **An already-initialized developer environment.** If `VCToolsInstallDir`, `WindowsSdkDir` and `INCLUDE` are set (the user is in a "Developer PowerShell"), use it as is. Fingerprint the captured variables, and warn if it disagrees with the manifest's `toolchain.msvc.version` constraint.
3. **vswhere.** `%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json -utf8`. This includes Build Tools installs (`-products *`). Select by the manifest constraint (`msvc = ">=19.40"`), else the newest stable release, ignoring prereleases unless `--prerelease`.
4. **clang-cl / LLVM.** `%ProgramFiles%\LLVM\bin`, or a VS-bundled LLVM (`VC\Tools\Llvm\x64\bin`). These still need the MSVC environment (STL and SDK), so they are discovered *as an overlay* on an MSVC instance.

**Environment capture** (once per `(instance, toolset version, host, target, SDK version, spectre libs)`):
- Run `cmd.exe /d /s /c ""<VS>\VC\Auxiliary\Build\vcvarsall.bat" x64 10.0.26100.0 -vcvars_ver=14.44 && set"` with a minimal parent environment.
- Diff against the minimal parent environment, and keep `PATH`, `INCLUDE`, `LIB`, `LIBPATH`, `VCToolsInstallDir`, `VCToolsVersion`, `WindowsSdkDir`, `WindowsSDKVersion`, `UCRTVersion`, `UniversalCRTSdkDir`, `VSINSTALLDIR`, `VCINSTALLDIR`.
- Store the result in `.cmakeplus/toolchains/<fp>.bin`, plus a machine-global copy in `%LOCALAPPDATA%\cmakeplus\toolchains` that is shared across projects.
- Re-validate cheaply on each build. Compare the mtimes of `cl.exe`, `link.exe`, `c1xx.dll`, `c2.dll` and the SDK's `um\windows.h` against the stored signature. Any change → re-fingerprint (hash the binaries again) [Estimated cost: 5 stats ≈ 0.1 ms].
- **Why not call vcvars per build:** it takes about 1–3 s per run [Estimated: it is a batch script that spawns several `reg query` and `where` processes; Measured in S2: 2.54 s for `vcvarsall x64` with VS 2026]. That would dominate the no-op path.

**Windows SDK:** chosen by constraint, else the newest installed under `Windows Kits\10\Include\*` that has `um\windows.h`. The SDK version is part of the fingerprint. `cmakeplus doctor` lists the installed SDKs and the one selected.

**Fingerprint (`ToolFingerprint`, Doc 4 §4.A.7):** BLAKE3 of `cl.exe` + `c1.dll` + `c1xx.dll` + `c2.dll` + `link.exe` + `lib.exe` + `mspdbcore.dll` (or clang-cl + clang + lld-link), plus version strings parsed from `cl` with no arguments (the banner), plus the SDK version, plus `envHash`. Cost: about 15 MB hashed ≈ 10 ms; done once per toolchain change [Estimated].

**Capability probes** (cached by fingerprint, run in parallel through `sched`). Each one compiles a 1-line TU, which is the only `try_compile`-like cost, and it is paid once per toolchain, not once per configure:

| Probe | Result |
|---|---|
| `/sourceDependencies` accepted | depFormat = `MsvcSourceDependencies` |
| `/showIncludes` prefix (localized) | prefix string for the fallback |
| `/scanDependencies` accepted (≥ 17.2) | modules scan capability |
| `/experimental:deterministic` accepted | determinism capability |
| `/pathmap:` accepted, and the effect is visible in the `.obj` (grep the object for the original path) | portable cache capability |
| `/d1trimfile:` effect on `__FILE__` | portable `__FILE__` |
| `/std:c++latest` / `/std:c++23preview` naming | std-flag mapping |
| `/Zc:preprocessor` | conformant preprocessor |
| Default `_MSC_VER`, `_MSVC_LANG` | identity sanity check |

## 8.2 Dependency output per compiler

| Compiler | Primary | Fallback | Notes |
|---|---|---|---|
| MSVC ≥ 16.7 | `/sourceDependencies <obj>.d.json` ([docs](https://learn.microsoft.com/cpp/build/reference/sourcedependencies)) | `/showIncludes` + prefix stripping | The JSON gives absolute paths, the PCH and imported modules; no locale problems. Ninja v1 executor: the wrapper converts the JSON to a Makefile-style depfile (`deps = gcc`), or uses `deps = msvc` with `/showIncludes`. Spike S1 decides which is faster. |
| clang-cl | `/clang:-MD /clang:-MF<file>` (Makefile depfile) | `/showIncludes` | clang-cl does not implement `/sourceDependencies` [needs verification] |
| Clang / GCC | `-MD -MF <obj>.d` | — | Make-format, with escaping rules (spaces, `$`, `#`, `\`). The parser is fuzzed. |
| Modules scan | MSVC `/scanDependencies` ([docs](https://learn.microsoft.com/cpp/build/reference/scandependencies)); `clang-scan-deps -format=p1689`; GCC `-fdeps-format=p1689r5 -fdeps-file=` | — | P1689R5 JSON |

**Why not `/showIncludes` as primary:** it is mixed into stdout with diagnostics, localized, and must be filtered from the user-visible output. It works (Ninja's `deps = msvc` is proven), but the JSON file is cleaner and also lists modules.

## 8.3 Option mapping (selected MSVC rows)

| Abstract option | MSVC | clang-cl | Clang/GCC | Class |
|---|---|---|---|---|
| `std = c++23` | `/std:c++latest` (until a stable `/std:c++23` exists; probed) | same | `-std=c++23` | pp + codegen |
| `opt = speed` | `/O2` | `/O2` | `-O2` | codegen |
| `debug = embedded` | `/Z7` | `/Z7` | `-g` | codegen (debug) |
| `debug = separate` | `/Zi /Fd<obj>.pdb` | `/Zi` (clang-cl emits per-object) | `-g -gsplit-dwarf` | codegen |
| `runtime = dynamic-debug` | `/MDd` | `/MDd` | n/a | **ABI** |
| `iterator_debug_level = 0` | `/D_ITERATOR_DEBUG_LEVEL=0` | same | n/a (libstdc++: `_GLIBCXX_ASSERTIONS` is separate) | **ABI** |
| `exceptions = true` | `/EHsc` | `/EHsc` | (default) | ABI-ish |
| `rtti = false` | `/GR-` | `/GR-` | `-fno-rtti` | ABI-ish |
| `conformance` | `/permissive- /Zc:__cplusplus /Zc:preprocessor /utf-8` | same | `-pedantic` (opt) | pp |
| `lto = full` | `/GL` (+ link `/LTCG`) | `-flto` | `-flto` | **ABI (object format)** |
| `warnings = high` | `/W4` | `/W4` | `-Wall -Wextra` | none (output only) |
| `warnings_as_errors` | `/WX` | `/WX` | `-Werror` | none |
| `external_includes` | `/external:I<dir> /external:W0` | `/imsvc` or `/external:I` | `-isystem` | pp |

Every row is tested in a "flag class" table test (Doc 4 §4.A.7).

**Defaults for MSVC:** `/nologo /utf-8 /permissive- /Zc:__cplusplus /Zc:preprocessor /EHsc /diagnostics:caret /FC`. Debug adds `/Od /Z7 /MDd /RTC1`. Release adds `/O2 /Ob2 /MD /DNDEBUG /Gy /Gw` (function and data sections for `/OPT:REF,ICF`).

## 8.4 Linking

### Link strategy per configuration (defaults; all overridable)

| Config | Linker | Flags | Rationale |
|---|---|---|---|
| Debug | link.exe | `/DEBUG:FULL /INCREMENTAL /OPT:NOREF /OPT:NOICF` | Fast relinks for the inner loop. Not cached. |
| Debug, `link.fast = true` | link.exe | `/DEBUG:FASTLINK /INCREMENTAL` | Fastest relinks. The PDB is not portable and some tools cannot read it. Opt-in with a warning. |
| Debug, `linker = "lld"` | lld-link | `/DEBUG /INCREMENTAL:NO` (lld has no incremental mode) | [Hypothesis] Faster full links than link.exe without incremental linking. Benchmark scenario L decides the default. |
| Release | link.exe | `/DEBUG:FULL /OPT:REF /OPT:ICF /INCREMENTAL:NO` | Cacheable, deterministic with `/Brepro` |
| Release + LTO | link.exe | `+ /LTCG` (`/LTCG:INCREMENTAL` is offered) | Memory-heavy, so a larger memory estimate (Doc 5 §5.7) |

- **Response files** are always used for link and lib (`@out/rsp/<hash>.rsp`). They are written as **UTF-16LE with BOM**, which link.exe and cl.exe accept, so that non-ASCII paths survive. The alternative is the ANSI code page, which corrupts such paths [needs verification per tool; probed at discovery].
- **Import libraries:** a DLL link produces `<name>.lib` + `<name>.exp`. The import lib is the artifact consumers depend on, which enables early cutoff (Doc 5 §5.11).
- **Runtime DLL deployment:** for executables and tests, a `DeployDlls` action places dependent DLLs (from vcpkg `bin/` or `debug/bin/` per config, and from project DLL targets) next to the executable. The list comes from a **transitive scan of the output's PE import table**, the same approach as vcpkg's applocal step, but as a declared graph action. The probe's DLL list alone misses find-module packages such as zlib; S2 measured 28/33 with it and 33/33 with the scan (Doc 9 §9.6.1).
- **Default system libraries:** every executable and DLL link includes `kernel32.lib user32.lib gdi32.lib winspool.lib shell32.lib ole32.lib oleaut32.lib uuid.lib comdlg32.lib advapi32.lib`, as Visual Studio and CMake do. Some packages rely on this set implicitly (S2). `link.default_libs = false` removes it.
- **Link order:** dependency link items are emitted in **topological order of the target graph, with each library after its dependents**, and deduplicated keeping the last occurrence. The order is deterministic. MSVC is order-insensitive for symbol resolution across libs in most cases, but GNU ld is not.

## 8.5 Deterministic output

| Toolchain | Flags | Remaining non-determinism |
|---|---|---|
| MSVC compile | `/Brepro` (undocumented; [needs verification]), or `/experimental:deterministic`, which reportedly implies `/Brepro` and warns about `__DATE__`/`__TIME__` ([Bazel #9466](https://github.com/bazelbuild/bazel/issues/9466)); `/d1trimfile:<root>` for `__FILE__`; `/pathmap:<root>=<token>` for debug info | PCH internals; `/Zi` PDB GUIDs |
| MSVC link | `/Brepro` (zeroes the COFF timestamp and derives the PDB GUID from content); `/PDBALTPATH:%_PDB%` to avoid embedding the absolute PDB path | Reported residual differences in debug directories and PDB contents ([msvcpp-normalize-pe](https://msvcpp-normalize-pe.readthedocs.io/en/latest/technical-details.html)). The oracle normalizes them (Doc 6 §6.8). |
| clang-cl + lld-link | `/Brepro`, `-ffile-prefix-map`, `/pdbaltpath:%_PDB%` | Few: clang and lld were designed for this ([LLVM blog](https://blog.llvm.org/2019/11/deterministic-builds-with-clang-and-lld.html)) |
| GCC/Clang (Linux) | `-ffile-prefix-map=<root>=.`, `SOURCE_DATE_EPOCH`, `-frandom-seed=<obj-path-hash>` (GCC, for LTO and anonymous-namespace symbols), `ar D` (deterministic archives) | Build-ID notes are derived from content (fine) |

`determinism = "strict"` (Release default) turns these on and makes `/experimental:deterministic` warnings errors. `"off"` is the Debug default, because `/Brepro` has no inner-loop cost but path mapping changes the debugging experience (Doc 7 §7.6).

## 8.6 Precompiled headers

- Manifest: `pch = "src/pch.h"` per target. Optionally `pch_reuse_from = "core"` to share a PCH across targets with identical compile options; CMake+ verifies that the options match and refuses otherwise.
- MSVC: one `Pch` action (`/Yc"pch.h" /Fp<target>.pch`, producing `pch.obj` too), and consumers get `/Yu"pch.h" /Fp... /FI"pch.h"`. The force-include means sources need no `#include "pch.h"` line, which keeps them portable to non-PCH builds.
- clang-cl: same flags. Clang/GCC: `-include pch.h` with a `.pch`/`.gch`.
- The PCH object must be linked (`pch.obj`). With `/Z7`, it carries type info that consumers reference.
- `cmakeplus report --pch` suggests PCH candidates from header-cost data (the profiler's per-TU header times).

## 8.7 Unity builds

- `unity = { enabled = true, batch = 16 }` per target or config. The generation algorithm is in Doc 6 §6.6.
- Files can opt out (`unity_exclude = ["src/weird.cpp"]`) when they have anonymous-namespace collisions or `#define` leakage.
- `cmakeplus check --unity-hygiene` builds each unity chunk *and* each member individually in a throwaway config to catch hidden dependencies between chunk members (post-v1).
- Default **off** in Debug (it hurts incremental edits), and **opt-in** in Release.

## 8.8 Diagnostics quality

- Parse MSVC diagnostics (`file(line,col): error Cxxxx: ...`) into structured records for the summary and for `--message-format=json` (consumed by editors).
- Paths in diagnostics are made clickable relative to the workspace (`/FC` makes MSVC print full paths).
- Linker errors: map `LNK2019`/`LNK2001` unresolved symbols back to "which target should have provided this", using symbol tables of built libraries (`dumpbin /symbols`-like reading of COFF archives; post-v1). Map `LNK2038` mismatches to the CMake+ compatibility check (Doc 7 §7.7) with the offending library named.
