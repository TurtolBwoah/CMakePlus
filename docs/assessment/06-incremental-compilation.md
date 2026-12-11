# 6. Incremental Compilation Design

## 6.1 Principles

1. **An output is valid only if a build-log record says which exact inputs produced it, and those inputs are unchanged now.** The absence of evidence means "rebuild".
2. **Compare each file only against its own recorded signature,** never against another file's timestamp. There is no "input newer than output" logic. This removes the whole class of clock-skew bugs.
3. **Every input that can change the bytes of an output is part of the key.** That includes the flags, the environment, the response-file contents and the compiler binary.
4. **Stale is a bug; over-building is a performance issue.** When in doubt, rebuild.

## 6.2 The rebuild decision: action key

`actionKey = BLAKE3(identity, inputContentDigest)`

`identity` is defined in Doc 5 §5.1. `inputContentDigest` is a hash over the sorted `(path, contentHash)` pairs of every explicit, implicit and discovered input.

| Input | Included as | Why |
|---|---|---|
| Source file | content hash | Obvious |
| Transitive headers (project, third-party, STL, SDK) | content hash of each discovered dependency | Any header change can change the object |
| Compiler binary and version | `ToolFingerprint.binaryHash` + version string | A new compiler means a new codegen. An in-place hotfix with the same version string is detected by the binary hash. |
| Compiler backend DLLs (`c1xx.dll`, `c2.dll`, `clang` resource dir) | inside `binaryHash` | `cl.exe` is a thin driver. The DLLs do the work. |
| Flags, include paths, macro definitions | part of argv in identity | |
| Configuration | implicitly via flags; config name **not** included | Two configs with identical flags *should* share (Doc 7 §7.8) |
| Target dependencies | via the link inputs' content hashes; for compiles, via usage requirements already present in the flags | No separate "target dep" input is needed. Including one would over-build. |
| Environment variables that affect compilation | `envHash` in the tool fingerprint (§6.3) | `INCLUDE`, `CL` and similar silently change compiles |
| System and SDK headers | discovered deps (content) + `sdkHash` | |
| Response-file contents | content, in identity | A different `.rsp` content behind the same path must rebuild |
| PCH | the `.pch` content hash as an implicit input | |
| Working directory | identity | Relative paths in argv resolve against it |
| `cmakeplus` version and key-schema version | key prefix | A rule-mapping change in CMake+ must invalidate |

## 6.3 Environment variables

The child-process environment is **constructed**, not inherited (Doc 5 §5.12). Variables that compilers read are either removed or captured into `envHash`:

| Compiler | Variable | Effect | Policy |
|---|---|---|---|
| MSVC | `INCLUDE` | Extra include dirs after `/I` | Set from the captured vcvars environment. A user value is removed unless `env.passthrough` includes it. |
| MSVC | `LIB`, `LIBPATH` | Library and `#using` search paths | As above |
| MSVC | `CL`, `_CL_` | Extra flags prepended or appended to every `cl` invocation | **Removed.** If passed through, they are put in the key and a warning is printed. |
| MSVC | `LINK`, `_LINK_` | Same for `link.exe` | Removed, as above |
| MSVC | `PATH` | Which DLLs `cl` loads (`mspdb*.dll`) | Reduced to the toolchain bin dirs; part of `envHash` |
| MSVC | `VSLANG` / VS language pack | Diagnostic language and the `/showIncludes` prefix | Part of `envHash` when the `/showIncludes` fallback is used |
| MSVC | `TMP`, `TEMP` | Temporary files only | Set to `out/.tmp`; **excluded** from the key |
| GCC/Clang | `CPATH`, `C_INCLUDE_PATH`, `CPLUS_INCLUDE_PATH`, `OBJC_INCLUDE_PATH` | Implicit include dirs | Removed unless passed through |
| GCC/Clang | `LIBRARY_PATH`, `GCC_EXEC_PREFIX`, `COMPILER_PATH` | Link and tool search | Removed unless passed through |
| Clang | `CCC_OVERRIDE_OPTIONS` | Rewrites the command line | Removed |
| Apple Clang | `SDKROOT`, `MACOSX_DEPLOYMENT_TARGET` | Target SDK and ABI | Captured into the toolchain fp |
| All | `SOURCE_DATE_EPOCH` | `__DATE__`/`__TIME__` in GCC/Clang | Set to a fixed value for deterministic builds |
| All | `LANG`, `LC_ALL` | Diagnostic language | Fixed to `C`/`en_US.UTF-8` for children. Not in the key. |

## 6.4 Change detection: options and recommendation

| Approach | No-op cost | Correctness | Failure modes |
|---|---|---|---|
| **mtime "newer than output"** (Make, Ninja) | One stat per input | Good in practice | Misses a file replaced by an *older* copy (restore from backup, `cp -p`, some VCS tools, archive extraction). Breaks with clock skew between the file server and the build machine. Sub-second races. |
| **mtime "changed from recorded"** | One stat per input | Better: any mtime change, forward or backward, counts | Misses a content change with an identical mtime: same-tick writes ("racy" files), tools that deliberately preserve mtime |
| **Content hash always** | One open + read + hash per input | Best | Cost: ~50–150 µs per small file on Windows including open/close and Defender [Estimated]. 3,300 inputs ≈ 0.2–0.5 s per no-op. Too slow for the no-op target. |
| **Hybrid (chosen)** | One stat per input; hash only when the signature differs or is racy | As good as content hashing | — |

### Hybrid algorithm (recommended)

```
FileSig = { mtime (100ns), size, fileId (NTFS 64/128-bit), changeTime (NTFS ChangeTime) }

check(input):
  sig_now = stat(input)                       // batched, memoized per build
  rec     = recorded {sig, contentHash, recordedAt}
  if sig_now == rec.sig and not racy(rec):   return Unchanged
  h = hash(input)                             // memoized per build per (fileId, sig)
  if h == rec.contentHash:                    update rec.sig lazily; return Unchanged
  return Changed

racy(rec) = |rec.sig.mtime - rec.recordedAt| < RACY_WINDOW
RACY_WINDOW = 2 s on local NTFS/ReFS; 2 s on network and FAT volumes (2-second mtime granularity on FAT)
```

- **`changeTime`** (NTFS `FILE_BASIC_INFO.ChangeTime`) changes on any metadata or data write and **cannot be set by ordinary user-mode APIs**, unlike `LastWriteTime`, which `SetFileTime` can rewind. Including it defeats "preserve mtime" tools. Where it is unavailable (some SMB servers, FAT), the hybrid falls back to `mtime + size + fileId`, and files on such volumes are marked racy for one extra build.
- **`fileId`** detects replace-by-rename. Editors that save through a temp file plus rename produce a new file ID, even when the mtime was preserved.
- **Cost estimate [Estimated]:** reference project no-op: 3,300 stats (300 sources + ~3,000 unique headers including STL and SDK) at 5–20 µs ≈ 16–66 ms single-threaded, about 5–20 ms across 4 I/O threads. With batched directory enumeration (headers cluster in a few hundred directories), about 200–400 directory reads at 20–100 µs ≈ 4–40 ms total. A branch switch touching 2,000 headers adds 2,000 hashes × ~100 µs ≈ 0.2 s, about 1% of the recompile it triggers anyway.
- **Ninja executor (v1) caveat:** under Ninja the decision is Ninja's mtime-newer-than. CMake+ adds a **pre-pass** before invoking Ninja: for discovered dependencies listed in `.ninja_deps` (read through `ninja -t deps`, or by parsing the format directly), it checks `changeTime` and `fileId` against CMake+'s own record. If a file changed while its mtime went backward, CMake+ deletes the outputs of the affected edges, and Ninja rebuilds missing outputs unconditionally. This keeps v1 correct in the "older copy restored" case at a cost of one extra stat pass [Hypothesis: < 30 ms; measured in S1]. If S1 shows the pre-pass is too slow, accept Ninja's semantics and document the limitation (`cmakeplus build --paranoid` = always run the pre-pass).

## 6.5 Hard cases

### 6.5.1 A newly added header shadows an existing one

**Scenario.** `a.cpp` has `#include "util/log.h"`. The include path is `-Iinclude -Ithird_party/x/include`. On the last build, `log.h` resolved to `third_party/x/include/util/log.h`. The user now adds `include/util/log.h`. The discovered dependencies of `a.cpp` list only the file that was *found*. The new file is not an input, so a plain dependency check sees nothing changed. **Make and Ninja both miss this case.**

**Solution: watched-directory signatures.**
1. For each compile, compute the **search chain** from the flags: for quoted includes, the includer's own directory, then MSVC's "directories of the currently open include files, in reverse order", then `/I` dirs in order, then `INCLUDE`. For angle includes, `/I` and then `INCLUDE`. GCC/Clang use `-iquote`, `-I`, `-isystem` and the built-in dirs.
2. For each discovered header `h` that resolved under search directory `D_k` with relative name `r = h − D_k`, every earlier directory `D_i` (i < k) is a place where a new file `D_i/r` would shadow it. Record the **directory `D_i/dirname(r)`** (and its nearest existing ancestor, if it does not exist yet) as a *watched directory* for this action.
3. Store, per watched directory, its `mtime + fileId` signature. On NTFS a directory's last-write time changes when an entry is added, removed or renamed.
4. At check time, stat the watched directories (deduplicated across the whole build: typically a few hundred). If one changed, check precisely whether `D_i/r` now exists for each affected `(action, r)`. If it does → `Dirty(reason = ShadowingHeader, culprit = D_i/r)`.
5. **Cost [Estimated]:** a few hundred directory stats, plus precise checks only after a directory change. ≤ 10 ms per no-op for the reference project.
6. Directories that do not exist yet: watch the nearest existing ancestor. Creating `include/util/` changes `include/`'s mtime.
7. Limitation: on network volumes where directory mtimes are not maintained, the precise check runs every build for actions whose search chain crosses such a volume (`cmakeplus doctor` reports this).

### 6.5.2 Deleted headers

- A discovered dependency that no longer exists → `Dirty(reason = InputMissing)`. The compile re-runs. If the `#include` is still there, the compiler fails with the right error. If the include was removed together with the header, the compile succeeds and the new dependency list no longer contains it.
- A deleted *generated* header (its generator removed from the manifest): the stale file in `out/` would still be found by `-Iout/gen`. **Stale-output cleanup:** after planning, any file under `out/<cfg>/` that is recorded as an output of an action *that no longer exists in the graph* is deleted before execution (a "garbage outputs" pass, like `ninja -t cleandead`). This prevents a deleted generator's header from silently satisfying an include.

### 6.5.3 Files modified during a build

- Take each input's signature **before** spawning (explicit and implicit inputs, plus last build's discovered dependencies).
- After the process exits, re-stat the explicit inputs and *all* newly discovered dependencies. If any input's `changeTime` or `mtime` is later than the action's start time minus the racy window, or differs from the pre-spawn signature, the action is **tainted**:
  - its outputs are kept (the build continues, which is useful for the developer),
  - its record is written with a **poison signature** for the tainted input, so the next build re-runs it,
  - it is **never stored in the cache**,
  - a note is printed: `note: src/a.cpp changed during compilation; it will be rebuilt next time`.

### 6.5.4 Clock skew and network drives

- Because signatures are compared only against themselves (principle 2), skew between the client and the file server cannot cause false up-to-date decisions.
- Future timestamps (mtime > now + 5 s) produce a warning naming the file. The file is treated as racy, so its content is always hashed until the clock catches up.
- SMB may report `fileId = 0` or unstable IDs. Detect that per volume at start-up (`GetVolumeInformationByHandleW` flags plus a stability probe) and drop `fileId` from signatures on those volumes.
- Source trees on network drives are supported but not optimized. `cmakeplus doctor` recommends a local or Dev Drive checkout.

## 6.6 PCH and unity builds

- **PCH:** a `Pch` action produces `.pch` and its `/Yc` object. Every consumer has the `.pch` as an implicit input (by content hash) plus `/Yu` and `/Fp` in its argv. A header change inside the PCH rebuilds the PCH. If the PCH's *content* is unchanged, consumers are not rebuilt. MSVC PCHs are not byte-deterministic across runs (they embed absolute paths and memory-layout details [Hypothesis; verify in spike S6]), so in practice a PCH rebuild cascades. Accept this. PCH actions are cacheable only under identical source roots (the path mapping cannot remap paths inside a `.pch`).
- **Unity builds:** CMake+ generates `unity_<n>.cpp` files (a generated-source action, write-if-changed) that `#include` member sources in a **stable order**: sorted by path, chunked by a target-configured size. Adding a file re-chunks only from the insertion point onward. Chunk boundaries use **content-defined chunking over the sorted path list** (a boundary is declared where `hash(path) mod K == 0`), so one added file disturbs one chunk on average instead of all later chunks [Hypothesis; validate with the oracle and the scenario 4 benchmarks].

## 6.7 Link-level incrementality

- `Link` inputs: objects and libraries by content hash. An object that rebuilt to identical bytes (deterministic flags) skips the link entirely (early cutoff, Doc 5 §5.11).
- `/INCREMENTAL` (Debug default): the `.ilk` is an implicit in/out artifact and **excluded from the key**. Incremental links are not cached, because the `.ilk` state makes the output history-dependent.
- Import-library cutoff (Doc 5 §5.11): DLL consumers relink only if the import library's content changed.

## 6.8 Rebuild oracle (correctness harness)

**Goal:** prove the absence of stale-output bugs by checking, after every step of a sequence of edits, that the incremental build is indistinguishable from a clean build.

**Corpus:**
- `oracle/small`: 3 targets (static lib, DLL, exe), PCH, a generated header, one custom command.
- `oracle/shadow`: two include dirs designed for §6.5.1.
- `oracle/vcpkg`: two vcpkg dependencies, Debug and Release.
- `oracle/unity`: a unity-enabled target with 40 files.
- `oracle/modules`: once modules exist.

**Mutation operators** (each is a scripted file-system or configuration change):

| Operator | Exercises |
|---|---|
| edit `.cpp` content | basic |
| edit a widely included header | transitive dependencies |
| touch without change | no rebuild expected (over-build check) |
| replace a file with an *older* copy (mtime set back with `SetFileTime`) | §6.4 hybrid |
| add a shadowing header | §6.5.1 |
| delete a header (with and without removing its include) | §6.5.2 |
| modify a file *during* a build (hook in the test executor: modify after spawn of the N-th action) | §6.5.3 |
| change a flag in the manifest | identity |
| set or unset `CL`, `INCLUDE`, `_CL_` in the invoking environment | §6.3 |
| switch toolset version (two MSVC toolsets installed on CI) | tool fingerprint |
| add or remove a file matched by a glob | Doc 2, assumption 5 |
| change a generator's input so its output is identical | restat / early cutoff |
| kill the build at a random action (crash injection), then rebuild | Doc 5 §5.11 |
| corrupt the last 1–100 bytes of the build log | log recovery |
| switch configuration Debug → Release → Debug | config isolation |
| clear the cache / poison a cache entry (Doc 7 §7.5) | cache correctness |

**Procedure per step:**
1. Apply the mutation in workspace **W**. Run an incremental `cmakeplus build`.
2. Copy the source tree state to a fresh workspace **W′** *at the same absolute path* (W is moved aside, then moved back afterward), so that paths match. Run a clean `cmakeplus build --no-cache`.
3. **Compare:**
   - the set of output files (names), which must be equal;
   - for every object, library and executable: **byte equality** under deterministic flags (Doc 8 §8.5). Where MSVC is not fully deterministic (PDB GUIDs and age, COFF timestamps without `/Brepro`), compare after **normalization** with a PE/COFF normalizer (zero the timestamp fields and the PDB GUID; an approach like msvcpp-normalize-pe's ([docs](https://msvcpp-normalize-pe.readthedocs.io/en/latest/technical-details.html)));
   - run each built test executable, and require the same results;
   - **over-build report:** the set of actions executed by the incremental build vs the expected minimal set computed by the harness from the mutation. Over-building is reported as a warning metric, not a failure.
4. Any difference in steps 3a–3c fails the test **with the full mutation history and seed**, which makes it reproducible.

**Randomized mode:** sequences of 20–50 random operators, seeded, run nightly. Failures are shrunk to a minimal sequence (delta debugging over the operator list).

**Gate:** the oracle runs in CI on every PR (deterministic sequences, about 10 minutes) and nightly (randomized, about 2 hours). **Zero divergences** is a milestone exit criterion from M2 on (Doc 12).
