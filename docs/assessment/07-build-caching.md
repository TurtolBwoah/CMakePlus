# 7. Build Caching Design

## 7.1 Scope

| Action | Cached by default | Rationale |
|---|---|---|
| `Compile` with `/Z7`, or `/Zi` + per-object `/Fd` | **Yes** | The main win |
| `Compile` with shared-PDB `/Zi` or `/ZI` | **No** | Shared PDBs are not cacheable ([sccache README](https://docs.rs/crate/sccache/0.14.0/source/README.md); [Mozilla bug 1318370](https://bugzilla.mozilla.org/show_bug.cgi?id=1318370)). `/ZI` makes output depend on edit-and-continue state. |
| `Scan` (P1689) | Yes | Cheap but numerous |
| `Pch` | Yes, **absolute-path mode only** | A PCH embeds absolute paths |
| `Archive` | Yes | Cheap to compute, but caching saves the I/O of re-reading objects |
| `Link` Release (non-incremental) | Yes | Large saving on all-hit builds (Doc 1, scenario B) |
| `Link` with `/INCREMENTAL` | **No** | History-dependent output (`.ilk`) |
| `Link` with `/DEBUG:FASTLINK` | **No** | The PDB references object files by path, so restored copies are fragile |
| `Custom` | **Opt-in** (`cacheable = true`) | Hermeticity cannot be verified (Doc 5 §5.12) |
| `Copy`, `Stamp`, `CollateDyndep` | No | Cheaper to redo |

**Rule:** never trade correctness for hit rate (Ground Rule 5). Every "no" above is a correctness decision.

## 7.2 Cache key composition

Lookup is **two-level**, as in ccache's direct mode. Before a compile has run on this machine, we do not know which headers it reads, so we cannot hash them.

- **Level 1, the manifest key:** `K1 = H(schema, identity_portable, H(source content))`. `K1` maps to a **manifest**: a list of up to 8 *candidate dependency sets* seen for this key. Each set is a list of `(portablePath, searchDirIndex, relName)` entries.
- **Level 2, the action key:** for each candidate set, hash the *current* local content of each listed file and verify the include-resolution constraints (below). If all files exist and resolve the same way, `K2 = H(K1, sorted (portablePath, contentHash)...)`. `K2` maps to an `ActionResult` (output digests, stdout and stderr digests, exit code).

| Key component | Level | Included as | Why |
|---|---|---|---|
| Key-schema version + Windhover rule-mapping version | K1 | constant prefix | A mapping bug fix must invalidate old entries |
| Action kind | K1 | enum | |
| Compiler identity | K1 | `binaryHash` of driver + backend DLLs + version + target | Codegen depends on the exact compiler build. The binary *path* is excluded, which allows sharing across install locations. |
| Final argv | K1 | portable form (paths mapped, §7.6) | Every flag |
| Response-file content | K1 | portable form | |
| Environment | K1 | `envHash` (portable form) | Doc 6 §6.3 |
| Windows SDK version + `sdkHash` | K1 | | SDK headers are discovered dependencies anyway. This adds a cheap guard against an SDK library change in link keys. |
| Source content | K1 | BLAKE3 | |
| Discovered headers' content | K2 | BLAKE3 per header | Transitive inputs |
| Include-resolution constraints | K2 verification | For each dep: "`relName` does not exist in search dirs `0..searchDirIndex-1`" | **Shadowing-header correctness across machines** (Doc 6 §6.5.1). ccache's direct mode may share this blind spot [needs verification]. |
| PCH content | K2 | BLAKE3 of the `.pch` | |
| Link inputs (objects, libs, `.def`, `.res`, manifests) | K1 (all declared) | BLAKE3 | Link inputs are fully declared. No K2 is needed. |
| **Excluded:** configuration *name* | — | — | Two configs with identical effective flags may share (§7.8) |
| **Excluded:** absolute source and build roots | — | — | Portability (§7.6). **Except** in absolute-path mode, where they are included. |
| **Excluded:** timestamps, user name, machine name | — | — | They must not affect outputs. Deterministic flags (Doc 8 §8.5) ensure this. |

## 7.3 Storage layout

Root: `%LOCALAPPDATA%\windhover\cache\v1\` (configurable; per-user; no admin rights needed).

```
v1/
  cas/<aa>/<digest-hex>          # blobs, optionally zstd-compressed (header byte marks codec)
  ac/<aa>/<K2-hex>               # ActionResult (small, versioned binary)
  mf/<aa>/<K1-hex>               # manifests: candidate dependency sets
  tmp/                           # staging; same volume as cas/ for atomic rename
  stats/<aa>                     # per-shard counters: hits, misses, bytes
  CACHEDIR.TAG                   # tells backup tools to skip
  config.toml                    # quota, compression, mode
```

- **256 shards** (the first byte of the digest) keep directory sizes NTFS-friendly.
- **Writes:** blob → `tmp/<random>` → digest verified → `MoveFileExW` into `cas/`. If the target already exists, the temp file is discarded (content-addressed, so it is the same content). The `ActionResult` is written **last**, after all of its blobs exist, so a reader never sees an AC entry with missing blobs (except after eviction, which is handled as a miss).
- **Restores:** copy blob → the output path's temp file → rename. On **ReFS (Dev Drive)**, use block cloning (`FSCTL_DUPLICATE_EXTENTS_TO_FILE`) for near-zero-cost copy-on-write restores [Hypothesis: large I/O saving for all-hit builds; benchmark scenario 9]. **No hard links.** `link /INCREMENTAL` and some tools modify outputs in place, which would corrupt the cached blob.
- **Compression:** zstd level 1 by default for blobs > 4 KiB. Objects compress roughly 3–5× [Estimated: typical COFF with `/Z7` debug sections]. Decompression is faster than disk.

## 7.4 Invalidation and eviction

- **No invalidation by design.** Keys are content-addressed. A change in any input yields a different key. A schema change bumps the root namespace (`v1` → `v2`), and the old one is garbage-collected in bulk.
- **Last-use tracking:** on hit, `SetFileTime` updates the AC entry's mtime (NTFS last-access updates are disabled by default and cannot be relied on).
- **Quota:** default 10 GiB (configurable). GC triggers when tracked bytes exceed the quota after a build:
  1. Evict AC and manifest entries by oldest mtime until under 90% of the quota.
  2. **Mark:** read the surviving AC entries and collect the referenced digests.
  3. **Sweep:** delete unreferenced blobs older than 1 hour. The grace period protects concurrent writers that have stored blobs but not yet their AC entry.
- GC takes a cache-wide lock file (`LockFileEx`), so only one GC runs at a time. Builds never take that lock. Readers tolerate blobs disappearing (treated as a miss).

## 7.5 Verification and poisoning prevention

| Threat | Prevention |
|---|---|
| Storing outputs of a failed or tainted action | Stores happen only for exit 0, all declared outputs present, not tainted (Doc 6 §6.5.3), and no undeclared-input violation (Doc 5 §5.12) |
| A torn or corrupted blob | The digest is computed from the stored bytes on write. **Re-verified on every restore** (BLAKE3 ≈ 1+ GB/s per core [Estimated from BLAKE3's published performance class]; 300 MB restored ≈ 0.1–0.3 s). Mismatch → delete the blob, count it, treat as a miss. |
| **Key incompleteness** (an input that affects output is missing from the key): *the* real risk | (1) Toolchain flag classification tests (Doc 4 §4.A.7). (2) The rebuild oracle runs with the cache on (Doc 6 §6.8). (3) **Sampling verifier:** `cache.verify_rate = 0.01` re-executes 1% of hits in the background and compares the outputs byte for byte (normalized where needed). A mismatch disables caching for that rule class and asks for a bug report with both artifacts. |
| Non-deterministic tools producing different bytes for the same key | Not a correctness problem if both outputs are valid. It does break early cutoff. The verifier detects it and reports the rule. |
| Concurrent writers on the same key | Both write identical-content blobs (no-op on conflict). For AC entries, last writer wins, and both are valid. |
| Malicious or buggy remote entries | Trust model, §7.10 |
| A user editing files inside the cache | Verified on restore |

## 7.6 Portability: path-relative keys

- A `PathMapper` (Doc 4 §4.A.5) rewrites absolute paths in argv, response files, the environment and dependency lists into **named roots**: `$SRC` (workspace root), `$OUT` (build root), `$VCPKG` (vcpkg installed tree), `$MSVC` (`VCToolsInstallDir`), `$SDK` (`WindowsSdkDir`), and user-declared roots. Paths outside every named root stay absolute and make the key machine-specific (reported by `wind explain --cache`).
- **The key is portable only if the outputs are too.** Objects embed paths in debug info and `__FILE__`. Two modes, therefore:

| Mode | Key contains | Compiler flags | Cross-checkout sharing | Debugging experience |
|---|---|---|---|---|
| **absolute** (default for the local cache) | absolute roots | none extra | Same path only | Native: the PDB points at real paths |
| **portable** (opt-in; default for a CI-populated remote) | named roots | MSVC: `/pathmap:<root>=<token>` (undocumented, verify in spike S6) + `/d1trimfile:` for `__FILE__`. Clang/GCC: `-ffile-prefix-map=<root>=<token>` ([LLVM blog](https://blog.llvm.org/2019/11/deterministic-builds-with-clang-and-lld.html)). | Any path | The debugger needs source mapping. Use a VS "source file search path" or a canonical-root convention. |

- **A pragmatic alternative**, documented as a recipe: build everywhere at a canonical root (for example a `subst` drive `B:\`), and use absolute mode. Many game studios do this.
- If the toolchain lacks a path-mapping capability (flag probe at discovery fails), portable mode is **refused** for that toolchain. It never falls back silently.

## 7.7 Compatibility: compiler, ABI and configuration

- The compiler identity in K1 means objects from different toolsets never mix.
- ABI-affecting flags (`/MD[d]`, `_ITERATOR_DEBUG_LEVEL`, `/GL`, `/std`, `/EH`, `/GR`, `/Zc:*`, calling convention, `/arch`) are in argv and therefore in the key. Cache correctness does not depend on classifying them.
- **Link-time consistency** is enforced separately by `model` (Doc 4 §4.B.2). All objects and libraries in a link must agree on runtime library, IDL and `/GL`. Dependencies are checked through their recorded `CompatInfo` (Doc 9 §9.8) *before* the link runs, which turns LNK2038 into a precise Windhover diagnostic.

## 7.8 Debug/Release shareability matrix (MSVC)

"Share" means "the same cached artifact may satisfy both configurations' actions". The key decides this automatically: if the effective inputs are identical, the key is identical. The matrix documents which cases *can* coincide, and which Windhover must refuse even when a user asks.

| Artifact | Debug (`/Od /MDd /Z7 _DEBUG IDL=2`) ↔ Release (`/O2 /MD NDEBUG IDL=0`) | Conditions / reason |
|---|---|---|
| Output of a config-independent code generator (protoc, flatc, embed, shader compile with fixed flags) | **Share safely** | Same command and inputs, so the same key. Automatic. |
| Configuration-independent tool binaries built by the project (for example a generator `.exe` built once in Release and used by both configs) | **Share safely**, explicit `host_tool = true` | The tool is built in a fixed "host" config; the consumers only run it |
| P1689 scan output / `/sourceDependencies` | **Share only if preprocessor-relevant flags are equal** | Scans depend on `_DEBUG`/`NDEBUG` and include paths, so they normally differ. Automatic via the key. |
| Unity-file sources and generated sources | **Share safely** | Generated text that does not depend on the config |
| Objects (`.obj`) | **Never** across Debug ↔ Release | Different codegen, CRT, IDL and defines. Different keys. |
| Objects between two *custom* configs with identical effective flags (for example `Release` and `Profile` differing only in link flags) | **Share safely** | Same key. Automatic. |
| PCH | **Never** across configs | Flags must match exactly. PCHs are also path-bound. |
| BMIs (modules) | **Never** across configs | Flag-specific and compiler-build-specific |
| `/GL` (LTCG) objects | **Never** into non-LTCG links | They contain intermediate code that only `/LTCG` with the same toolset can consume |
| Static libs and DLLs of *dependencies* (vcpkg), Release → Debug project | **Explicit opt-in only** (`deps.release_in_debug = true`) | **Every** condition must hold: (1) the project's Debug config uses `/MD`, not `/MDd`; (2) `_ITERATOR_DEBUG_LEVEL=0` project-wide; (3) no `_DEBUG` in the project's defines (use a custom `MYPROJ_DEBUG` instead); (4) dependencies built with the matching triplet (`VCPKG_BUILD_TYPE=release`, `/MD`); (5) no dependency header changes layout under the project's own debug macros (unverifiable by Windhover, so it is a documented user responsibility, with a warning listing the C++ dependencies that expose STL types in their API). Windhover checks 1–4 and refuses the build if any fails. The resulting "Debug" config is really "Release-runtime with `/Od`", and Windhover names it in its output (`debug (release-runtime)`). |
| Static libs and DLLs of dependencies with **C-only ABI** (zlib, libpng, sqlite3, freetype) in Debug projects using `/MDd` | **Opt-in, per package** (`[deps.zlib] release_in_debug = true`) | Safe when no CRT objects (FILE*, malloc'd memory freed across the boundary, `errno`) and no C++ types cross the boundary, and the DLL owns its own CRT state. Windhover cannot prove this. It requires an explicit per-package flag, and a list of known C-ABI ports suggests the flag. Static libs with `/MD` objects linked into `/MDd` images are **refused**: the `RuntimeLibrary` `FAILIFMISMATCH` makes LNK2038 certain. |
| PDBs | **Never** | Tied to specific binaries by GUID and age |
| Test results | **Never** | |

## 7.9 MSVC PDB complications

| Debug format | Where debug info lives | Cacheable compile | Link behavior | Verdict |
|---|---|---|---|---|
| `/Z7` | Inside each `.obj` (`.debug$S`/`.debug$T`) | **Yes** | link.exe merges type info into the final PDB (`/DEBUG:FULL`): slower links with larger objects [Hypothesis: +10–40% Debug link time vs `/Zi`; benchmark scenario L] | **Default** |
| `/Zi` + shared `/Fd` (MSVC and CMake default) | One PDB per target, written by all compiles through `mspdbsrv.exe` (needs `/FS` in parallel builds) | **No** | Fast type merging (already done at compile) | Supported, cache off |
| `/Zi` + per-object `/Fd<obj>.pdb` | One PDB per object | **Yes, absolute mode only.** The object references its PDB by absolute path. A relocated restore gives LNK4099 and missing debug info. | Like `/Z7` | Optional |
| `/ZI` (Edit and Continue) | Shared PDB, E&C-compatible codegen | **No** | Requires `/INCREMENTAL` | Supported as a dev-loop option, cache off |
| Link `/DEBUG:FASTLINK` | The PDB references object-file debug info in place | n/a | Faster links. The PDB breaks if objects move or rebuild. | Opt-in. The link is not cached. |
| lld-link `/DEBUG:GHASH` | Uses precomputed type hashes | n/a | Faster type merging [Hypothesis] | Evaluate in spike S6 |

## 7.10 Remote cache: protocol and trust model

**Protocol (decision D4).** Do not invent one. Implement the **Bazel Remote Execution API v2 cache subset** (ActionCache + CAS + ByteStream). For v1 transport, start with the **HTTP/1.1 cache protocol** popularized by bazel-remote (`GET/PUT /ac/<hash>`, `/cas/<hash>`). That gives immediate compatibility with bazel-remote, nginx-WebDAV setups, and commercial REAPI services through their HTTP endpoints, without a gRPC dependency on Windows. gRPC REAPI comes post-1.0.

Mapping: our `K2` → REAPI `Action` digest (we construct a synthetic `Command` + `Action` proto so the digests are REAPI-valid); `ActionResult` → REAPI `ActionResult` (`output_files` with digests, `stdout_digest`, `exit_code`). The manifest level (`K1` → candidate sets) has no REAPI equivalent and is stored as a CAS blob whose digest is looked up through an AC entry keyed by `K1` with a distinct "manifest" command marker.

**Trust model:**

| Writer | Default permission | Reason |
|---|---|---|
| CI on protected branches, clean checkout, pinned toolchain image | **Read + write** to the shared namespace | Reproducible environment |
| Developer machines | **Read-only** to the shared namespace. Optional read + write to a **personal namespace**. | A dev machine can have local toolchain patches, uncommitted generated files outside the key, or malware. AC entries cannot be verified by the reader: a CAS blob is self-verifying, but the AC *mapping* is not. |
| Anyone else | None | |

- Authentication is a bearer token or mTLS, read from the user's credential store (Windows Credential Manager) and never from the manifest.
- **Namespaces** (REAPI `instance_name`) separate trust domains (`ci/main`, `user/<name>`) and toolchain images.
- Every downloaded blob is digest-verified. AC results from the remote additionally pass the sampling verifier at a higher rate (5% by default).

## 7.11 Comparison with existing caches

| | ccache | sccache | FASTBuild | Bazel remote cache | **This design** |
|---|---|---|---|---|---|
| Scope | Compiles | Compiles (C/C++, Rust, CUDA) | Compiles (+ distribution) | All actions | Compiles, archives, Release links, opt-in customs |
| Key | Direct mode (manifest of headers) or preprocessor output | Preprocessor output (C/C++) | Preprocessed output hash [needs verification] | Action digest: command + input root digest (all inputs declared up front) | Two-level direct mode with **include-resolution verification** |
| MSVC `/Zi` | Unsupported | Per-object `/Fd` only | Handles it via its own PDB strategy [needs verification] | n/a | `/Z7` default; per-object `/Fd` in absolute mode |
| Portability | `base_dir` rewriting | Basedirs | Path config | Hermetic sandbox paths | Named roots + capability-checked path mapping |
| Remote | HTTP, Redis | S3, GCS, Azure, Redis, GHA, … | Network share | REAPI | REAPI over HTTP → gRPC |
| Process cost | One wrapper per compile | Wrapper + server | In-process | In-process | In-process (native), wrapper (Ninja v1) |

**Positioning:** for compile-only caching, sccache plus `/Z7` is already good, and Windhover v0.x can simply **use it** as a launcher (`[cache] backend = "sccache"`) before our own cache lands. Our own cache adds value for link and archive caching, early cutoff integrated with the build log, include-resolution-safe direct mode, and diagnostics (`wind explain --cache`).

## 7.12 Cache lookup and store flow

```mermaid
flowchart TD
  a([Action is dirty]) --> c0{cacheable?}
  c0 -- no --> run
  c0 -- yes --> k1[Compute K1<br/>portable identity + source hash]
  k1 --> m{manifest K1<br/>local or remote?}
  m -- none --> run[Execute action]
  m -- found --> cand[For each candidate dep set:<br/>stat + hash listed files,<br/>verify include resolution]
  cand --> k2{any candidate<br/>fully matches?}
  k2 -- no --> run
  k2 -- yes --> ac{AC entry K2?}
  ac -- no --> run
  ac -- yes --> fetch[Fetch blobs<br/>verify digests]
  fetch -- digest mismatch / missing --> run
  fetch -- ok --> restore[Restore outputs atomically<br/>replay stdout/stderr]
  restore --> rec[Record in build log<br/>with discovered deps from candidate]
  run --> ok{exit 0, outputs present,<br/>not tainted, no undeclared inputs?}
  ok -- no --> fail([Fail / do not store])
  ok -- yes --> deps[Parse discovered deps<br/>compute K2 from actual deps]
  deps --> put[Store blobs to CAS<br/>then AC K2<br/>then add dep set to manifest K1]
  put --> rec
  rec --> done([Succeeded])
```
