# ADR-002: `std::expected` for expected failures, exceptions only for bugs

- **Status:** accepted
- **Date:** 2026-12-12
- **Decision tag:** D8

## Context

A build tool's failures are mostly data: a bad manifest, a missing compiler, a failing
process. They must flow into good diagnostics, and the common path must be cheap.

## Decision

Every function that can fail in an expected way returns `diag::Result<T>`
(`std::expected<T, diag::Error>`), marked `[[nodiscard]]` (MSVC `/we4834`, GCC/Clang
`-Werror=unused-result`). `diag::Error` carries a stable code (E0101...), a message, an
optional source location and notes/help. Phases that should report every problem (manifest
validation) collect into `diag::Diagnostics` instead of stopping at the first error.
Exceptions are reserved for programming errors and resource exhaustion; `main` catches
them and writes a crash report. toml++ is built with `TOML_EXCEPTIONS=0`.

## Alternatives considered

- **Exceptions everywhere.** Costly on Windows when thrown, and they make error paths
  invisible in signatures.
- **Error codes + out-parameters.** Lose the rich context the diagnostics need.

## Consequences

- Requires a C++23 standard library with `<expected>`: MSVC 19.40+, GCC 14 (13 works),
  Clang with libc++ (Clang 18 cannot use libstdc++'s `<expected>`).
