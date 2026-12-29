# ADR-007: CMake only resolves packages, through a cached File API probe

- **Status:** accepted
- **Date:** 2026-12-12
- **Decision tag:** D3

## Context

vcpkg ports describe their usage as CMake package configs (`*Config.cmake`,
`*Targets.cmake`). These are programs in a Turing-complete language and rely heavily on
generator expressions. Windhover needs only the result for each configuration: include
folders, defines, compile options and libraries.

## Decision

- CMake runs only to resolve packages. Windhover writes a small probe project under
  `.windhover/probe/<hash>/`, with one subdirectory per package reference, and configures
  it once with the vcpkg toolchain and the project's compilers (Ninja Multi-Config, Debug
  and Release). It reads the result through the CMake File API (codemodel-v2) and
  subtracts a baseline target, so only what the package adds remains.
- The result is cached, keyed by the probe text and the installed ABI files. Builds that
  don't change dependencies never start CMake.
- Two cheaper paths come before the probe: CPS files (read directly) and
  `manual = { ... }` (no probe at all).
- `wind import cmake` reuses the same File API reader (`pkg/fileapi`).

## Alternatives considered

- **Parsing `*Targets.cmake` natively.** That would mean reimplementing the CMake
  language and generator expressions, and it would still break on find modules
  (`FindZLIB`) and custom logic.
- **Calling CMake on every build.** This costs seconds per build and works against
  instant configure (Doc 18 L1).

## Consequences

- The first resolve of a dependency set costs one CMake configure, a few seconds. Later
  builds cost a stat of the stamp files.
- CMake must be installed when packages are used. E3113 says so.
- Some information is not in the File API (for example DLL locations of `UNKNOWN`
  imported targets), so DLL deployment scans PE imports instead (Doc 9 §9.6.1).
- Revisit when CPS is common enough in vcpkg ports to make the probe the exception.
