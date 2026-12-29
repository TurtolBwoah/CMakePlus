# 19. Performance Plan: What to Build Next, from Flame Graphs of Windhover, CMake and Meson

Written 2026-12-14. This plan comes from profiling the same projects built by Windhover, CMake + Ninja
and Meson + Ninja, plus targeted experiments on Windhover's own code. It lists only changes that
move a number a user feels: clean build time, edit-to-binary time, no-op time, or all-hit cache
time. It builds on Doc 18 (speed levers L1 to L12) and says which levers the data supports, which
are already done, and which new ones are worth more than expected.

Every item must pass the rebuild oracle (`tests/oracle`) before it ships (Ground Rule 5).

## 19.1 How the data was made

- **Machine:** the shared 4-core Linux container (GCC 13.3, Clang 18.1 + libc++, CMake 3.28.3,
  Meson 1.12, the vendored Ninja 1.12.1 for all three tools). Timings move up to ~20% between runs.
- **Windhover:** a RelWithDebInfo build of `main` (31ea178) with frame pointers, so the profiles
  have names.
- **Profiler:** `perf record -g -F 2999` over the whole process tree (compilers, `sh`, `ar`, `ld`,
  wrappers), folded with Brendan Gregg's FlameGraph scripts. One SVG per tool and scenario.
- **Projects:** `bench/harness/gen_synthetic.py`:
  - *Overhead project:* 40 libraries × 50 near-empty TUs (2,001 files). Compile time is
    almost zero, so the tool's own cost shows.
  - *Real-code project:* 10 libraries × 20 TUs with real code (201 files).
- **Scenarios:** cold configure/plan, clean build, no-op, code edit in a leaf `.cpp`, comment
  appended to the header every TU includes, adding a new source file.
- **Script and outputs:** project files `flamegraph/tool-comparison/` (scripts in `scripts/`:
  `prof.sh` runs everything, `pchx.py` the PCH experiment, `tt.py` the `-ftime-trace` summary).

### Results (medians, seconds)

| Scenario | Overhead project: Windhover | CMake | Meson | Real code: Windhover | CMake | Meson |
|---|---|---|---|---|---|---|
| Cold configure / plan | **0.067** | 0.234 | 0.760 | **0.018** | 0.161 | 0.457 |
| No-op | 0.029 | 0.044 | **0.019** | 0.010 | 0.019 | **0.006** |
| Code edit in a leaf `.cpp` | 0.117 | 0.133 | **0.071** | **0.366** | 0.402 | 0.376 |

### Where the CPU goes (share of all samples in the process tree)

| | Clean, overhead project | Clean, real code | Leaf edit, real code |
|---|---|---|---|
| Compiler proper (`cc1plus`) | 54% | 95% | 70% |
| GCC's separate assembler (`as`) | 13% | 3.3% | 2.5% |
| GCC driver (`g++`) | 9% | 0.5% | 0.9% |
| **Windhover wrapper processes** (`wind __preserve-mtime`) | **11.6%** | 0.7% | — |
| `/bin/sh -c` that Ninja puts around every command | 7.3% | 0.4% | 0.4% |
| Linker (`ld`, GNU BFD) | — | — | **16%** |
| Windhover main process (prepass, signatures, trace) | — | — | 4.2% |

Of the wrapper's 11.6%, **84% is the dynamic loader** (`_dl_relocate_object`, symbol lookup,
static initializers of the 87 MB binary), not the wrapper's own work.

In the no-op, Windhover spends about half its time in its own prepass and half running Ninja,
**which then re-checks the same files the prepass just proved unchanged**. Meson's no-op is
Ninja alone.

### Targeted experiments

| Experiment | Result |
|---|---|
| Link `wind` (Debug, Clang, 52 MB): GNU ld / lld / mold | 1.03 s / 0.20 s / 0.15 s |
| Same, objects built with `-gsplit-dwarf` | 0.85 s / 0.13 s / **0.096 s (10.7× faster than today)** |
| `-gsplit-dwarf` effect on the full Debug build | none measurable (43.5 s vs 43.1 s); binary 52 → 45 MB |
| 56 Windhover sources, Clang Debug, -j4: no PCH | 122.3 s CPU, 31.3 s wall |
| … with a std-header PCH (today's `std_pch`) | 85.8 s CPU, 21.8 s wall (−30%) |
| … plus `-fpch-instantiate-templates` | 81.4 s CPU, 20.8 s wall |
| … plus `-fpch-codegen -fpch-debuginfo` | 78.5 s CPU, 20.0 s wall (−9% over plain PCH) |
| Wrapper start-up (`__preserve-mtime x -- /bin/true`) | 2.26 ms CPU dynamic, 1.76 ms static, 0.71 ms `/bin/true` alone |
| `-ftime-trace` over Windhover's self-build (109 TUs) | Backend 47 s of 194 s (24%); template instantiation ≥ 65 s; `std::vector` alone 87 s nested, `std::format` family ~10 s |

## 19.2 What the data says

1. **With real code the compiler is 95% of a clean build.** Anything that does not remove
   compiler or linker work is noise there. The large wins are: compiling less (cutoff, cache),
   compiling cheaper (PCH codegen, templates, modules) and linking cheaper.
2. **The inner loop is compile + link, and the link runs on GNU ld today.** On Linux Windhover uses
   the compiler's default linker. lld and mold are 5–7× faster, and 10× with split DWARF.
3. **The worst scenario is untouched:** a comment in a widely included header recompiles every
   TU (Doc 18 scenario 4a, 18 s in `bench/README.md`). Early cutoff saves the relink but not the
   200 compiles. None of the three tools avoids them.
4. **Windhover's own overhead is in process spawns, not in its algorithms.** The wrapper start-up
   and `sh -c` cost 19% of CPU on overhead-bound builds. That is why Meson wins no-op and tiny
   edits. On Windows, where `CreateProcess` is far slower than `fork`/`exec`, this matters more.
5. **Configure is already won:** 3.5–13× faster than CMake and 11–25× faster than Meson.
   Optimising the planner further is not worth a milestone.

## 19.3 The plan (ranked by user-visible gain per effort)

Each item: what to build, the evidence, the expected gain, why other tools don't have it, the
risk and its guardrail, where the code is, and how to prove it.

### P1. Fast linker by default on Linux (mold → lld → gold → bfd)

- **What:** toolchain discovery probes `mold` and `ld.lld` (also `ld.lld-<ver>` next to Clang)
  and links with `-fuse-ld=` the fastest one that links a probe program. `[toolchain] linker =
  "bfd" | "gold" | "lld" | "mold" | "auto"` overrides. Add `-Wl,--threads` where supported.
  The link step's linker is part of the action identity (already true for argv).
- **Evidence:** 1.03 s → 0.15 s for Windhover's own Debug link; the linker is 16–18% of CPU on a
  leaf edit even for a tiny 10-library program.
- **Gain:** 5–7× on every link, the step on the critical path of every edit.
- **Others:** CMake and Meson use the compiler default (bfd) unless the user knows to change it.
- **Risk:** linker-specific behaviour (`--as-needed`, symbol ordering). Guardrail: probe link +
  run; fall back with a note; oracle and full ctest with each linker in CI.
- **Code:** `src/toolchain/gcc/gcc.cpp`, `src/toolchain/discover.cpp` (capabilities cached per
  toolchain, `toolchain/detail/cache.hpp`).
- **Proof:** bench scenario 3b/3c and a new "big link" scenario (Windhover self-build edit).

### P2. Split DWARF + GDB index by default in Debug (Linux)

- **What:** `-gsplit-dwarf` on compiles, `-Wl,--gdb-index` on links (lld/mold/gold support it)
  in Debug. `.dwo` files become declared outputs of the compile (cache, cutoff, deploy, clean).
  `debug_info = "split" | "full"` in configs overrides. The Windows analogue (`/Z7`) is already
  the default.
- **Evidence:** link 0.15 s → 0.096 s (mold), 0.20 → 0.13 (lld); total build unchanged.
- **Gain:** a further ~1.5× on links; smaller objects in the cache and in remote transfers.
- **Others:** neither CMake nor Meson turns it on; Chromium does by hand.
- **Risk:** debuggers need the `.dwo` next to the object path; cached objects must restore their
  `.dwo` too, and portable cache keys must keep relative `DW_AT_GNU_dwo_name`
  (`-fdebug-prefix-map`). Guardrail: a test that runs `gdb -batch -ex 'info functions'` or
  `lldb` on a cached-restored binary.
- **Code:** `src/toolchain/gcc/gcc.cpp`, `src/graph/builder.cpp` (extra outputs),
  `src/exec/cached.cpp` (multi-output already exists for PCH).

### P3. Pre-compile cutoff: skip compiles when an edit cannot change the object (new)

- **What:** store, per source and header in the input signatures, a **token-position hash**:
  the hash of every preprocessing token *with its line and column*, comments and whitespace
  removed except where they move a token. When a file's mtime/content changed but its
  token-position hash did not, it is treated as unchanged: its dependents are not invalidated
  and Ninja is not told about it (re-stamp it in `inputs.sig`). This covers comment text edits,
  edits inside comments that keep line counts, trailing comments, comment lines appended at the
  end of a file, and whitespace after the last token on a line. An edit that moves any token
  (adds a line above code, re-indents) still recompiles and still gets today's
  post-compile early cutoff.
- **Why line+column:** `__LINE__`, assertions and DWARF line/column tables depend on token
  positions, so a pure token hash would be wrong. With positions, the preprocessed token
  stream the compiler sees is identical, so the object is identical: a proof, not a heuristic.
  Whitespace that separates tokens is covered too, because changing it moves the next token's
  column (this matters for `#x` stringizing). Raw strings and `_Pragma` are tokens, so edits in
  them change the hash. Excluded: files read as data (`#embed`, resources), compiles with
  `-C`/`-CC` (comments kept in the output) or `-fdirectives-only`, and any input the lexer
  fails on (it then falls back to today's behaviour).
- **Evidence:** scenario 4a (comment in a common header) is 18 s today for 201 TUs, the same as
  a clean build; with this it becomes the cost of hashing the edited file (~ms).
- **Gain:** the edit that people make most often while reading code (fixing a doc comment,
  adding a `// TODO`) goes from a full rebuild to a no-op. Also for `.cpp` files (3a: no compile,
  not just no link).
- **Others:** no build system or cache does this. ccache/sccache hash preprocessed output or
  raw files; Ninja, Make, MSBuild, Meson, CMake use mtimes.
- **Risk:** a tokenizer bug skips a needed compile. Guardrails: the lexer is small (C++
  preprocessing tokens only: identifiers, pp-numbers, literals incl. raw strings, punctuators,
  line splices, `//` and `/* */`); fuzz it against `clang -E -P` with `-dD`-free output
  comparison; oracle operator "comment edit" and "edit that moves a token"; a sampling verifier
  (like the cache verifier) that occasionally compiles anyway and compares the object; a
  per-project kill switch `[build] token_cutoff = false`.
- **Code:** new `src/fp/tokens.cpp`; `src/exec/prepass.cpp` (`invalidateChangedInputs`,
  `recordInputSignatures`).

### P4. Remove process spawns from the hot path

Three parts, in order of payoff per effort:

- **P4a. Do not run Ninja when the prepass proves nothing changed.** The prepass already stats
  every recorded input. If no input, output or manifest changed, print "no work to do" and
  exit. **Gain:** no-op roughly halves (29 → ~15 ms on 2,001 files), ahead of Meson.
  **Risk:** outputs deleted by hand; guardrail: the prepass also stats outputs (cheap, one
  `stat` each, already in the signature file).
- **P4b. Take the wrappers out of process.** Today every compile is `ninja → sh → wind
  __preserve-mtime → g++`. Patch the vendored Ninja (we own it: `third_party/ninja`) with a
  native `restat_if_equivalent` edge attribute (compare output bytes before and after, keep the
  old mtime when equal: the same logic as `exec::runPreservingMtime`) and a native cache
  lookup hook that calls into Windhover's cache library. Short term, link a separate tiny static
  helper (`windhover-run`, no libstdc++ iostreams, no static initializers) instead of the
  87 MB main binary: the loader cost is 84% of the wrapper's time.
  **Gain:** −11.6% CPU on overhead-bound builds; ~1.5 ms less latency per action on Linux,
  far more on Windows. This is the Gate G1 decision (ADR-005) with data.
- **P4c. Exec without `/bin/sh`.** Ninja on POSIX runs every command through `/bin/sh -c`.
  Windhover writes the commands itself and never needs a shell; add a `shell = 0` edge flag in
  the vendored Ninja that `posix_spawn`s the argv directly. **Gain:** −7.3% CPU on
  overhead-bound builds.
- **Others:** CMake and Meson cannot do this because they don't ship their own executor.
- **Code:** `src/cli/build.cpp`, `src/exec/prepass.cpp`, `src/exec/ninja.cpp`,
  `third_party/ninja/src/{build,subprocess-posix,subprocess-win32}.cc`.

### P5. Resolve the whole build against the cache before running anything (new)

- **What:** today each cached action asks the cache from its own wrapper process, one HTTP
  request at a time. Instead, at plan time compute every action's direct cache key in-process
  (the prepass already has the input hashes), look them all up at once against the local store
  and the remote (parallel HTTP/1.1 keep-alive or HTTP/2 multiplexed; bazel-remote's AC/CAS),
  download hits in parallel, restore outputs, and hand Ninja a graph where hits are already
  up to date. Ninja then runs only the misses.
- **Plus prefetch:** `wind fetch` (and an optional git `post-checkout`/`post-merge` hook
  that `wind init` can install) runs the same resolution in the background right after
  `git pull`, so the build that follows starts with warm objects.
- **Gain:** an all-hit build becomes "download at line rate + link", with no process per
  action. On Windows that removes thousands of `CreateProcess` calls. Doc 18 L2's 5–20×
  claim becomes reachable for large projects, where per-request latency dominates today.
- **Others:** sccache/ccache are per-invocation by design. Bazel/Buck2 batch remote lookups, but
  need their own build language.
- **Status:** done. Hits are restored in-process and written to Ninja's logs instead of into the
  graph (see "Restoring before Ninja starts" in `docs/design/m5-notes.md`). All-hit build of
  1,001 empty files: 1.09 s before, 0.12 s after.
- **Risk:** keys computed in-process must equal the wrapper's keys; guardrail: a debug mode that
  computes both and asserts equality, plus the existing verifier.
- **Code:** `src/cache/remote.cpp`, `src/cache/store.cpp`, `src/exec/cached.cpp`,
  `src/platform/http*`.

### P6. PCH that also shares code generation (Clang, clang-cl)

- **What:** when Windhover builds a PCH (`pch`, `std_pch`) with Clang, add
  `-fpch-instantiate-templates`, and in Debug also `-fpch-codegen -fpch-debuginfo`: compile the
  PCH once more into an object that is linked into the target (Windhover owns the graph, so this
  is one extra action and one extra link input). Add `--gc-sections` for that object.
- **Evidence:** 85.8 s → 78.5 s CPU (−9%) on top of the std PCH on Windhover's own sources; Clang
  docs warn it can lose in optimised builds, so Debug only by default.
- **Others:** CMake's `target_precompile_headers` cannot express the extra object
  ([CMake issue 21133](https://gitlab.kitware.com/cmake/cmake/-/issues/21133), open).
- **Risk:** non-self-contained headers fail with `-fpch-instantiate-templates`; the std PCH is
  self-contained by construction. Guardrail: fall back per target on a PCH build error.
- **Code:** `src/model/std_headers.cpp`, `src/graph/builder.cpp`, `src/toolchain/gcc/gcc.cpp`.

### P7. Schedule by measured critical path (new for Ninja-based tools)

- **What:** the vendored Ninja 1.12.1 already has critical-path scheduling, but every edge
  weighs 1 (`EdgeWeightHeuristic` in `third_party/ninja/src/build.cc`). Feed it each action's
  measured duration from Windhover's `trace.json` history (written into `build.ninja` as an edge
  variable, e.g. `weight = 12860`), so the 13 s `catch_amalgamated.cpp` starts first instead of
  whenever Ninja reaches it.
- **Evidence:** the self-build's critical path is 13.9 s of 57 s at -j4 and is one TU; the
  report already computes it (`report` → "best possible parallel speedup: 15.1x").
- **Gain:** small at -j4, 10–30% on clean builds on 16–64 cores where one long TU or link
  otherwise ends up last [Hypothesis; measure with `-j16` on a larger box].
- **Others:** Ninja upstream chose weight 1 because it has no timing history it trusts with
  ccache ([PR 2177](https://github.com/ninja-build/ninja/pull/2177)). Windhover knows which steps
  were cache hits and can exclude them.
- **Code:** `src/exec/ninja.cpp`, `src/profile/profile.cpp`, `third_party/ninja/src/build.cc`.

### P8. Component builds for Debug: shared libraries + interface cutoff (new on Linux)

- **What:** an opt-in `[configs.debug] link_mode = "component"` builds every internal `static`
  target as a shared library in that config only. An edit in a library relinks only that `.so`.
  Its consumers relink only when its exported interface changes: write an interface stub next to
  each `.so` (the sorted dynamic symbol table, or `llvm-ifs` output) with write-if-changed, and
  make consumers depend on the stub (`restat`). This is Doc 18 L3's import-library cutoff,
  extended to Linux and to static libraries. On Windows, generate the `.def` exports like CMake's
  `WINDOWS_EXPORT_ALL_SYMBOLS`.
- **Gain:** on large programs, an edit in a deep library relinks a small `.so` instead of the
  whole executable and every test binary (the self-build relinks 14 binaries for one edit in a
  common module).
- **Others:** Chromium's "component build" (hand-written GN). Nobody does it from an unchanged
  manifest.
- **Risk:** static-init order, ODR differences, `static` state duplicated across libraries.
  Guardrail: opt-in; `wind check --component` builds and runs tests in both modes; the
  oracle compares like with like.
- **Code:** `src/model/model.cpp`, `src/graph/builder.cpp`, `src/exec/deploy.cpp` (rpath / DLL
  copy).

### P9. Compile-time debt finder: templates and headers (new)

- **What:** extend `report` (it already reads `-ftime-trace`) with:
  - `report --templates`: the instantiations that cost the most across the build, with how many
    TUs repeat each one. For the top ones, `wind templates --apply <target>` writes
    `extern template` declarations into a generated header and one TU with the explicit
    instantiations (suggest-first, like `pch --apply`). Built with the declarations at the
    end of the owning headers instead of a generated header: see "Shared template
    instantiations" in [m6-notes](../design/m6-notes.md).
  - Header cost attribution per *include edge*: "`cli.hpp` costs 747 ms in 10 TUs, 80% of it
    through `<chrono>` via `profile.hpp`", so users can cut the one include that matters.
- **Evidence:** template instantiation ≥ 65 s of 194 s compiler time in the self-build; backend
  24%; `std::vector` and `std::format` families top the list.
- **Others:** ClangBuildAnalyzer does offline summaries; no build tool turns them into an edit.
- **Risk:** `extern template` changes where code is emitted; suggest-only, oracle-checked.
- **Code:** `src/profile/profile.cpp`, `src/cli/pch.cpp` (pattern to copy).

### P10. Change journals instead of stat walks for very large trees (new)

- **What:** on Windows, read the NTFS/ReFS change journal with
  `FSCTL_READ_UNPRIVILEGED_USN_JOURNAL` (no admin needed, Windows 10 1709+ [verify]) from the
  USN recorded at the end of the last build; only files in the journal are re-stat'ed. On Linux,
  batch the `statx` calls on a thread pool (or `io_uring`) instead of one thread. Fall back to
  the full walk when the journal wrapped or the volume changed.
- **Gain:** no-op and edit-start cost becomes proportional to what changed, not to the number
  of inputs (today ~1 ms per 100 inputs, Doc 18 / bench README): seconds saved on 100k-file
  trees, irrelevant on small ones.
- **Others:** Ninja, MSBuild and Meson stat everything; Bazel/Buck2 need a watcher daemon.
  The journal gives daemon-like speed without a daemon (ADR-008 still holds).
- **Code:** `src/platform/win32`, `src/platform/posix`, `src/exec/prepass.cpp`.
- **Outcome (2026-12-25): done without the journal.** Measured with `spikes/noop/stat_bench.cpp` on
  GitHub's Windows Server 2022 and 2025 runners (NTFS, 4 cores):

  | 10,000 files | 1 thread | 4 threads |
  |---|---|---|
  | open, query, close (before) | 125-177 ms | 48-74 ms |
  | `NtQueryInformationByName` (now) | 43-52 ms | 17-22 ms |
  | list the folders | 9-61 ms | 8-32 ms |

  The by-name query gives the same answer as an open handle for every file. The folder listing is no faster on the system drive and
  NTFS updates it late (hard links, open files), so it could miss a change. The journal does work without
  admin rights and reads 31,000 records in about 1 ms, but it saves only ~20 ms per 10,000 files
  over the by-name query, for these risks and limits: it wraps (100,000 new files were enough), it is
  not on every volume (the runners' `D:` has none), and a skipped check must also account for renamed
  parent folders, junctions and files on other volumes. Revisit it if a real tree has 100k+ inputs
  (276-342 ms by name there).

### P11. Speculative builds: build before the user asks (new)

- **What:** `wind watch [targets]` (foreground, explicit; not a daemon) runs the normal
  build whenever a source is saved, at low CPU priority, cancelling and restarting on further
  saves, and writes nothing a normal build would not. `wind build` then finds the work done.
  VS / VS Code integration can start it with the folder.
- **Gain:** perceived edit-to-binary time goes toward zero for edits followed by a pause.
- **Others:** IDEs do background *checks*, not real builds; Bazel's `ibazel` is a wrapper.
- **Risk:** half-saved files; guardrail: debounce, and every build is the ordinary, oracle-
  checked build (no special state).

### P12. Thin archives

- **What:** `gcc-ar qcsDT` / `llvm-ar --thin` for internal static libraries (archives that are
  never installed). The archive stores paths instead of copying every object.
- **Gain:** archive steps become ~constant time; CMake's `ar qc` + `ranlib` was 17% of CPU on
  the real-code leaf edit (Windhover is already at 2.4% thanks to `gcc-ar`). Small alone; take it
  with P1.
- **Risk:** archives that `install`/packaging copy must be full; only for internal ones.

## 19.4 Longer-term bets (watch, prototype, don't schedule yet)

- **LLVM CAS / include-tree caching.** Apple's fork of Clang computes inputs with
  `clang-scan-deps` into a content-addressed store and caches `-cc1` by them; upstreaming
  (PRs 114096, 114103) was under review in late 2025
  ([LLVM Discourse](https://discourse.llvm.org/t/llvmcas-upstreaming/72696)). When it lands,
  Windhover's cache can use it for exact, preprocessor-free keys.
- **Automatic header units / reduced BMIs** for external (vcpkg) headers once modules are
  supported in the graph (Doc 5 §5.3). `import std` already works (Clang + libc++).
- **Incremental linking on Linux** (the Wild linker's stated goal, not shipped as of
  [0.8, Jan 2026](https://phoronix.com/news/wild-linker-0.8)). Re-measure yearly.

## 19.5 Measured and not worth a milestone

| Idea | Why not |
|---|---|
| Faster planner / zero-copy `graph.bin` | Plan is 18–67 ms, 9–27× ahead of CMake and Meson; `Graph::deserialize` is ~4 ms of a no-op |
| Statically linking the main binary only | Saves 0.5 ms per wrapper call; P4b removes the call instead |
| Prefer Clang over GCC to avoid `as` | 3% on real code; a `doctor` hint at most, never a silent toolchain switch |
| Planner path normalisation micro-optimisations | Visible in the plan flame graph but each < 10 ms |

## 19.6 Suggested order

1. P1 + P12 (linker + thin archives): days, biggest edit-loop win.
2. P2 (split DWARF).
3. P4a (skip Ninja on no-op).
4. P3 (token-position cutoff), with its fuzzer and oracle operators.
5. P4b/P4c (vendored Ninja changes; G1).
6. P5 (plan-time cache resolution + prefetch).
7. P6, P7.
8. P8, P9, P11, P10.

After each step, re-run `flamegraph/tool-comparison/scripts/prof.sh` and the bench harness, and
update `bench/README.md` with before/after numbers.
