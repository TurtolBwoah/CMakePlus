# 17. Open Questions and Decisions for the Project Owner

Each question lists the default assumed in these documents and what changes if the answer differs.

| # | Question | Default assumed | If the answer differs |
|---|---|---|---|
| Q1 | **Will Kitware accept the name CMake+?** (closed: renamed to Windhover in December 2026) | Ask before the first public release | If they object: rename (mechanical, Doc 2, assumption 8) |
| Q2 | **Team size and weekly hours?** | 1 developer, ~15 h/week | 3 FTE → extended v1.0 scope (native executor if G1 passes, macOS, modules, `.sln`), ~10–12 months (Doc 12 §12.2) |
| Q3 | **Is the primary goal speed or simplicity and correctness?** | **Answered by the owner: both — simple and much faster than CMake.** Doc 18 is the speed strategy; correctness still comes first. | — |
| Q4 | **Who are the first users beyond the owner?** | Small Windows/MSVC game and app teams | Open-source library authors → Linux/macOS and CMake-package *export* (consumers still use CMake) move up. Export of CPS/CMake config files becomes a v1 feature. |
| Q5 | **Is a dependency on CMake inside the dependency pipeline acceptable?** (Doc 1 §1.4) | Yes: CMake confined to vcpkg and the cached probe | No → only CPS/pkg-config/manual packages are supported, which today means most vcpkg ports are unusable. Strongly discouraged. |
| Q6 | **Visual Studio integration depth for v1:** Open Folder (launch/tasks JSON) or generated `.sln`/`.vcxproj`? | Open Folder in v1; `.sln` post-1.0 | `.sln` in v1 → +150–250 h and higher maintenance (R8) |
| Q7 | **Default dependency linkage:** static libs + dynamic CRT (`static-md`) or vcpkg's default dynamic (`x64-windows`)? | `static-md` | Dynamic → DLL deployment actions everywhere, more runtime-DLL edge cases |
| Q8 | **Should Release-dependencies-in-Debug be offered at all in v1?** | Yes, as a checked opt-in (Doc 9 §9.7) | No → simpler, and dependency build cost stays 2× |
| Q9 | **Remote cache in v1: read-only client, or not at all?** | HTTP REAPI-compatible client in M5, read-only for developers | Not at all → saves ~60 h; teams use vcpkg binary caching + sccache instead |
| Q10 | **Minimum supported Visual Studio version?** | VS 2022 17.10+ (MSVC 19.40) and newer | Older → `/sourceDependencies` still exists (16.7+), but C++23 library gaps hit Windhover's own build if Windhover must also build *with* old MSVC (separate question: Windhover's own build compiler vs supported user toolchains) |
| Q11 | **License?** | Apache-2.0 (compatible with vendored Ninja, BLAKE3, etc.; patent grant) | MIT also fine; GPL would complicate adoption by studios |
| Q12 | **Distribution channel?** | Zip with `windhover.exe` + `ninja.exe`; winget and scoop manifests at v0.9 | MSI → code signing needed earlier |
| Q13 | **Telemetry?** | None (vcpkg's own telemetry setting is passed through) | Opt-in anonymous performance data would help validate the hypotheses, but adds privacy and maintenance work |
| Q14 | **Is ARM64 Windows a v1 target (as host or target)?** | Target: yes via toolchain files (cross from x64); host: post-1.0 | Host in v1 → an ARM64 CI runner and S5 matrix extension |
| Q15 | **C++ modules in v1?** | No (designed for, not shipped) | Yes → S8 becomes a gate in M2; +200–300 h; only realistic in the 3-FTE case |
| Q16 | **Should custom commands default to non-cacheable** (Doc 5 §5.12)? | Yes | Default cacheable → higher hit rates, risk of poisoning from non-hermetic tools |
| Q17 | **Which owner project is the reference project** for Plan Zero and the benchmarks? | Unspecified; Doc 1 uses a synthetic 300-TU reference | The real project's numbers replace every [Estimated] figure in Doc 1 |

## Decisions already taken in this assessment (revisit only with new evidence)

D1 Ninja executor through v1.0 · D2 no daemon · D3 CMake confined to the dependency probe · D4 REAPI-compatible cache protocol · D5 `/Z7` default · D6 name Windhover (CLI `wind`, no `.cpm`) · D7 dyndep-ready graph · D8 `std::expected` error handling. See Doc 1 §1.5.
