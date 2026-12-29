# ADR-005: Gate G1, the native executor, stays deferred (for now)

- **Status:** proposed (needs Windows data before it can be accepted)
- **Date:** 2026-12-12
- **Decision tag:** Gate G1 (Doc 12 M3/M4)

## Context

Doc 12 says to build `NativeExecutor` only if at least one of these holds on the benchmark corpus:

- (a) wrapper/spawn overhead is more than 10% of the all-hit clean-build time, *after* Windhover's own cache is designed;
- (b) mtime-semantics bugs are found in the field that the pre-pass cannot fix cheaply;
- (c) memory-related slowdowns of more than 15% in LTCG builds that static pools cannot fix.

The benchmark harness (`bench/`, Doc 13) now exists. Its first run was on Linux (4-core VM, GCC 13), not on the Windows reference machine (`bench/measurements.md`). It shows:

- The NinjaExecutor's own cost is small. No-op builds take 8 ms against 16 ms for CMake + Ninja on 201 TUs, and 22 ms against 31 ms on 1,001 TUs.
- The only per-action overhead Windhover adds is the `__preserve-mtime` wrapper used for early cutoff. It costs about 1.3 ms per compile at `-j1` with empty TUs (+7% on that worst case) and is lost in the noise with real code.
- The rebuild oracle has found no mtime bug that the pre-pass (Doc 6 §6.4) does not handle. This covers random sequences on the small and unity corpora with GCC and Clang.
- Nothing about LTCG has been measured.

## Decision

Keep the NinjaExecutor and do not start `NativeExecutor`. Linux shows none of (a)–(c). (a) cannot be decided until our own cache (M5) exists, as the criterion itself says.

Before this ADR becomes accepted, record on the Windows reference machine:

1. Scenarios 1, 2, 3 and 9b with MSVC. Process creation is slower on Windows, so the wrapper cost needs measuring there.
2. The same with `/GL` + `/LTCG` for (c).

## Alternatives considered

- **Start the native executor now.** This would remove the wrapper spawn and give exact cache and early-cutoff integration. It is about 300 h (Doc 12), and so far no measurement shows a problem it would solve.
- **Drop the wrapper and lose early cutoff.** Rejected, because early cutoff saves 22–44% on comment-only edits in the same benchmark.

## Consequences

- Linux support stays in M4, as planned for the case where G1 does not pass.
- Revisit this ADR if the Windows numbers show the wrapper above 5% of an all-hit clean build, or if the field reports an mtime bug that the pre-pass cannot handle.
