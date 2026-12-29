# Spike S2: Package Probe

**Question:** can Windhover turn installed vcpkg packages into correct compile and link flags without the user writing CMake, so that a program builds with raw `cl`/`link` and runs? This is go/no-go condition 1 in [Doc 1 §1.6](../assessment/01-executive-assessment.md). The design under test is [Doc 9 §9.6](../assessment/09-vcpkg-integration.md).

**Status:** batch 1 complete for `x64-windows-static-md` and `x64-windows` (DLLs). The corpus is 33 ports, short of the planned 50; the heavy ports come in batch 2.

## Setup

| Item | Value |
|---|---|
| Machine | 24 logical cores, Windows 11, NTFS |
| Compiler | Visual Studio Community 2026, MSVC toolset 14.52.37025 (v145), Windows SDK 10.0.26100.0 |
| vcpkg | tool 2026-10-29, registry baseline `93ad765c` |
| CMake (for the probe only) | 4.4.4, Ninja Multi-Config |
| Harness | `spikes/s2/s2.py` in the repository; corpus in `spikes/s2/ports.toml` |

**Method per port and configuration:**

1. `vcpkg install` (manifest mode) of all 33 ports into a work directory.
2. **One** CMake configure of a generated probe project: one executable per package, consumption lines derived automatically (step 3), File API `codemodel-v2` query. Configure only, never build.
3. Consumption lines come from the port's `usage` file (alternative blocks tried in order; the first whose targets exist wins), or, when there is no usable usage file, from a scan of the config files the port installed (taken from vcpkg's per-port file list), linking every non-deprecated library target except `*main` targets. **No per-port hints were used.**
4. Read include dirs (with system flag), defines, compile options, link libraries and runtime DLLs per config from the File API. Subtract a dependency-free baseline target to drop CMake's own defaults.
5. For DLL triplets, deploy runtime DLLs next to the executable: those the File API reports (`$<TARGET_RUNTIME_DLLS>`), plus a transitive scan of the executable's imports (`dumpbin /dependents`) against the triplet's `bin` (Release) or `debug/bin` (Debug) folder.
6. Compile a small consumer program that calls into the library with **raw `cl.exe`**, link it with **raw `link.exe`** using only those flags, run it, and require exit code 0 and the output `ok`.
7. Parity check: build the same consumer with CMake itself and run it.

## Results

| Triplet | Ports | Raw build + run passes (Debug **and** Release) | CMake parity | Probe configure (all ports, one run) | Hints needed |
|---|---|---|---|---|---|
| x64-windows-static-md | 33 | **33/33** | 33/33 | 8.9 s, 1 attempt | 0 |
| x64-windows, File API DLL list only | 33 | 28/33 | 33/33 | 8.8 s, 1 attempt | 0 |
| x64-windows, plus import scan | 33 | **33/33** | 33/33 | 8.8 s, 1 attempt | 0 |

**Resolution sources (static-md):** 19 ports through their `usage` file, 14 through the config-file scan.

**Ports:** fmt, spdlog, glm, nlohmann-json, zlib, libpng, bzip2, sqlite3, yaml-cpp, tinyxml2, pugixml, expat, catch2, gtest, benchmark, glfw3, lz4, zstd, eigen3, cxxopts, magic-enum, cli11, doctest, entt, xxhash, imgui, freetype, stb, lua, boost-container, openssl, curl, sdl2.

The probe correctly carried through what usually breaks hand-written integrations:

| Kind | Examples observed |
|---|---|
| Interface defines | `SPDLOG_FMT_EXTERNAL`, `SPDLOG_COMPILED_LIB` (spdlog); `XML_STATIC` (expat); `CURL_STATICLIB` (curl); `BENCHMARK_STATIC_DEFINE` (benchmark) |
| Interface compile options | `/utf-8` (fmt, spdlog), `/Zc:__cplusplus` (spdlog) |
| Transitive libraries | spdlog → fmt; curl → zlib; freetype → png, bzip2, brotli |
| System libraries | `bcrypt crypt32 secur32 ws2_32 iphlpapi` (curl); `crypt32 ws2_32` (openssl); `shlwapi` (benchmark); `winmm imm32 version setupapi` (sdl2) |
| Per-config library variants | `fmtd.lib` vs `fmt.lib`, `libcurl-d.lib`, `SDL2-staticd.lib` |
| Variable-based packages (no targets) | lua (`LUA_INCLUDE_DIR`, `LUA_LIBRARIES`), stb (`find_path`) |

## Findings

1. **Go condition 1 is met for this batch.** Package resolution through a cached CMake probe works with no per-port hints for 33 common ports. The probe costs about 9 s once per change of the dependency set, which supports the "near-instant configure" plan in [Doc 18](../assessment/18-speed-strategy.md) because it is cached by ABI hash and never runs on ordinary builds.
2. **Usage files contain alternatives, and taking all of them is wrong.** fmt's usage lists the compiled and the header-only variants, and taking both silently defined `FMT_HEADER_ONLY` while also linking `fmtd.lib`. lua's lists a block for a feature that was not installed. The fix, now in the harness and to be carried into Doc 9, is to treat each run of commands separated by prose as an alternative and take the first whose targets exist.
3. **The config scan must not link "main" targets.** Linking every exported library pulled in `benchmark_main`, which only worked by accident because the consumer's own `main` came first. Skip `*main` / `*WithMain` targets and record the choice.
4. **Config directories do not match port names** (`magic_enum`, `unofficial-sqlite3`, `boost_container`, `unofficial-lua`). Use vcpkg's installed-file list (`installed/vcpkg/info/<port>_<version>_<triplet>.list`) to find a port's config files.
5. **The default Windows library set** (`kernel32 user32 gdi32 …`) arrives from CMake as one fragment and must be part of Windhover's own default link line, as Visual Studio and CMake both do. Some packages rely on it implicitly.
6. **`$<TARGET_RUNTIME_DLLS>` is not enough to deploy DLLs.** Packages found through CMake's find modules (FindZLIB, FindPNG, FindBZip2) create `UNKNOWN IMPORTED` targets with no DLL location, so 5 ports failed with "DLL not found" (0xc0000135). freetype and curl failed too, because they depend on those DLLs. CMake's own build passed only because vcpkg's `applocal` post-build step scans imports. Windhover must deploy DLLs by scanning imports transitively against the triplet's `bin` directory, keyed per configuration. With that scan, 33/33 pass.
7. **PATH leakage gives wrong-binary runs, and some of them still pass.** Without the scan, the Release zlib test loaded a 32-bit `zlib1.dll` from another program's folder on PATH (0xc000007b). Worse, openssl **passed** while loading Git's `libcrypto-3-x64.dll` from PATH instead of the vcpkg build. A green test is no proof that the right binary ran. Doc 5's hermeticity rules should cover run steps too: test and run commands should get a PATH that leaves out unrelated folders, or at least record which DLLs were loaded.
8. **The vcvars environment capture took 2.54 s,** which confirms that it must be cached ([Doc 8 §8.1](../assessment/08-compiler-linker-integration.md) estimated 1–3 s).
9. Cold `vcpkg install` of the 33 ports (Debug + Release) took 12.6 min for `x64-windows-static-md` and 21.2 min for `x64-windows`, because the binary cache does not share artifacts across triplets. It is the dominant first-configure cost, as Doc 1 scenario G predicted.

## Not yet covered

- Heavy and tricky ports for batch 2: protobuf, abseil, grpc, opencv4, qtbase, assimp, bullet3, onetbb, harfbuzz, libjpeg-turbo, sfml, directxtk.
- Release-dependencies-in-Debug (Doc 9 §9.7) and the `.drectve` compatibility reader (spike S7).
- Consumers call one function each. A package whose less-used components need extra link items would not be caught.
