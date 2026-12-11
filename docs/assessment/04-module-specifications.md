# 4. Module Specifications

Conventions used in every interface below:
- `Result<T>` = `std::expected<T, Error>`, where `Error` is the `diag::Error` value type (§4.C.2).
- Declarations only. No bodies.
- Strong typedefs: `struct NodeId { uint32_t v; }` and similar types are not interchangeable.
- `Hash256` = 32-byte BLAKE3 digest. `Hash64` = xxh3-64, used only for in-memory tables and never persisted as identity.

---

## Tier A: full specification

### 4.A.1 `graph`: build graph engine

**Responsibilities.** Owns the immutable, after-planning DAG of actions and artifacts. Defines identity, static and order-only edges, dyndep slots, cycle detection and serialization. Has no knowledge of processes or caching.

**Internal architecture.** A bipartite graph of `Artifact` nodes (files) and `Action` nodes (commands), as in Ninja's node/edge split. It is stored in struct-of-arrays form with dense `uint32_t` ids and edges in CSR (compressed sparse row) arrays. Strings are interned in a single arena. The graph is built once by a `GraphBuilder`, then frozen. Dyndep additions go into a separate overlay (`DynEdges`) that is merged at schedule time and never mutates the frozen core.

**Key data structures.**

```
struct ArtifactId { uint32_t v; };
struct ActionId   { uint32_t v; };

enum class ArtifactKind : uint8_t { Source, Header, GeneratedSource, GeneratedHeader,
                                    Object, Bmi, Pch, StaticLib, ImportLib, SharedLib,
                                    Executable, Pdb, DepInfo, ScanInfo, DyndepFile, Stamp };

struct Artifact {
  PathId        path;          // interned, normalized, build-root-relative when possible
  ArtifactKind  kind;
  ActionId      producer;      // invalid for sources
  bool          isDeclaredOutput;
};

enum class ActionKind : uint8_t { Compile, Scan, CollateDyndep, Pch, Archive, Link,
                                  Custom, Copy, Stamp };

struct Action {
  ActionKind    kind;
  TargetId      target;
  ConfigId      config;
  ToolId        tool;               // toolchain-registered executable
  StringId      commandLine;        // the full, final argv joined canonically
  StringId      rspContent;         // empty if no response file
  EnvBlockId    env;                // captured, sanitized environment
  Hash256       identity;           // H(kind, tool fp, argv, rsp, env, declared input paths, output paths)
  span<ArtifactId> inputs;          // explicit
  span<ArtifactId> implicitInputs;  // statically known extra inputs (e.g. the PCH)
  span<ArtifactId> orderOnly;       // must exist before running, no rebuild trigger
  span<ArtifactId> outputs;
  span<ArtifactId> implicitOutputs; // e.g. .pdb, .ilk, .exp
  ArtifactId    depfile;            // dynamic header deps produced by this action
  ArtifactId    dyndepSource;       // invalid unless this action's edges are finalized late
  PoolId        pool;
  ActionFlags   flags;              // Restat, Cacheable, Console, Generator, Hermetic
};
```

**Public interface.**

```
class GraphBuilder {
public:
  explicit GraphBuilder(const model::ProjectModel&, const toolchain::Registry&);
  ArtifactId addSource(PathId);
  ActionId   addAction(ActionSpec spec);              // validates outputs unique
  Result<Graph> freeze() &&;                          // cycle check, output-uniqueness check
};

class Graph {
public:
  std::span<const Action>   actions() const noexcept;
  std::span<const Artifact> artifacts() const noexcept;
  ActionId  producerOf(ArtifactId) const noexcept;
  std::span<const ActionId> consumersOf(ArtifactId) const noexcept;
  std::span<const ActionId> topoOrder() const noexcept;
  Hash256   contentHash() const noexcept;             // identity of the whole graph
  Result<void> serialize(platform::File&) const;
  static Result<Graph> deserialize(std::span<const std::byte> mapped);
};

struct DyndepFragment {                                // result of a CollateDyndep action
  ActionId target;
  std::vector<ArtifactId> addedInputs;
  std::vector<ArtifactId> addedOutputs;                // e.g. BMIs
  bool restat;
};

class DynEdges {
public:
  Result<void> apply(const Graph&, const DyndepFragment&);  // rejects edits to started actions
  Result<void> checkCycles(const Graph&) const;
};

struct CycleReport { std::vector<ActionId> cycle; std::vector<std::string> explanation; };
```

**Dependencies:** `model`, `toolchain` (tool ids and fingerprints), `fp`, `diag`.
**Complexity:** **L.**
**Testing:** property-based tests (§4.T): random DAG generation, freeze/serialize/deserialize round trips, cycle injection, output-collision injection. Golden tests of the graph for example projects. Fuzzing of `deserialize`.
**Reuse:** no graph library is needed (Boost.Graph is overkill and slow to compile). Ninja's source is a design reference.

---

### 4.A.2 `sched`: scheduler

**Responsibilities.** Runs a set of ready tasks under resource constraints: CPU slots, memory budget, named pools, priorities from the critical path. Handles cancellation, fail-fast and keep-going modes. Used by the resolve phase in v1 and by `NativeExecutor` after gate G1. Detailed design: Doc 5 §5.6–5.10.

**Key data structures.**

```
enum class TaskState : uint8_t { Blocked, Ready, Waiting /*resources*/, Running,
                                 Succeeded, Failed, Skipped /*up to date or cache hit*/,
                                 Cancelled, UpstreamFailed };

struct ResourceRequest { uint16_t cpuSlots; uint32_t memMiB; PoolId pool; };

struct TaskRecord {
  ActionId        action;
  TaskState       state;
  uint32_t        pendingDeps;
  ResourceRequest req;
  int64_t         priority;          // critical-path length estimate, microseconds
};

struct SchedulerOptions {
  uint16_t   jobs;                   // default: logical cores
  uint64_t   memBudgetMiB;           // default: 80% of available physical memory at start
  FailMode   failMode;               // FailFast | KeepGoing(n)
  bool       useJobserver;           // participate in a GNU-make-style jobserver
};
```

**Public interface.**

```
class TaskSource {                    // implemented by exec and by resolve phase
public:
  virtual ~TaskSource() = default;
  virtual std::span<const ActionId> initialReady() = 0;
  virtual ResourceRequest estimate(ActionId) const = 0;
  virtual int64_t priority(ActionId) const = 0;
  virtual void start(ActionId, CompletionSink&) = 0;          // non-blocking
  virtual std::vector<ActionId> onFinished(ActionId, Outcome) = 0;  // returns newly ready
};

class Scheduler {
public:
  explicit Scheduler(SchedulerOptions);
  Result<RunSummary> run(TaskSource&, CancellationToken);
  void requestCancel(CancelReason) noexcept;                  // thread-safe
};
```

**Dependencies:** `graph` (ids), `platform` (CPU and memory queries, semaphores for the jobserver), `diag`.
**Complexity:** **L.**
**Testing:** a deterministic simulation harness with a fake `TaskSource` and virtual time. Assert no resource-budget violation, no start before dependencies, critical-path ordering, and that cancellation leaves no task `Running`. Stress tests with real processes.
**Reuse:** none for the core. A thread pool is a few hundred lines. `std::jthread` + `std::stop_token` handle cancellation propagation.

---

### 4.A.3 `exec`: executor backends (an adjunct of the build engine)

**Responsibilities.** Turns graph actions into processes. `NinjaExecutor` emits `build.ninja` and runs `ninja.exe`. `NativeExecutor` is a `TaskSource` over the graph. Shared code: process spawning, Job Objects, output capture, response-file materialization, atomic output commit.

**Public interface.**

```
class Executor {
public:
  virtual ~Executor() = default;
  virtual Result<BuildSummary> build(const graph::Graph&, const BuildRequest&,
                                     CancellationToken) = 0;
};

class NinjaExecutor final : public Executor { /* emits + runs vendored ninja */ };
class NativeExecutor final : public Executor { /* post-gate G1 */ };

struct ProcessSpec {
  std::filesystem::path exe;
  std::vector<std::wstring> argv;
  EnvBlockId env;
  std::filesystem::path cwd;
  bool captureStdout, captureStderr, mergeStreams;
};

class ProcessGroup {               // Windows: one Job Object; POSIX: process group
public:
  Result<ProcessHandle> spawn(const ProcessSpec&);
  void terminateAll(uint32_t exitCode) noexcept;
};
```

**Complexity:** `NinjaExecutor` **M**; `NativeExecutor` **L**.
**Testing:** Ninja output golden files; a run-and-compare against Ninja on the oracle corpus; Job Object kill tests with grandchild processes.
**Reuse:** vendored Ninja (Apache-2.0). Reproc or Boost.Process could replace the spawn layer, but Windows-specific needs (Job Objects, handle-inheritance allowlists through `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`) argue for about 600 lines of our own code.

---

### 4.A.4 `state`: incremental build engine

**Responsibilities.** Persists what was built, from what, and with what result. Decides whether an action is up to date. Records dynamically discovered dependencies. Recovers from crashes. Detailed design: Doc 5 §5.11 and Doc 6.

**Key data structures.**

```
struct FileSig {                      // what we remember about a file
  uint64_t mtimeNs;                   // last-write time, 100ns ticks on NTFS
  uint64_t size;
  uint64_t fileId;                    // NTFS file index / POSIX inode (detects replace)
  Hash256  content;                   // computed lazily; zero = not computed
};

struct ActionRecord {
  Hash256              actionKey;     // identity + input content (Doc 6 §6.2)
  Hash256              identity;      // Action::identity at time of run
  std::vector<PathId>  discoveredDeps;// headers, from /sourceDependencies or depfile
  std::vector<std::pair<PathId, FileSig>> inputSigs;
  std::vector<std::pair<PathId, FileSig>> outputSigs;
  uint64_t             startNs, endNs;
  uint32_t             exitCode;
  uint32_t             peakMemMiB;    // for scheduler estimates
};
```

**Public interface.**

```
class BuildState {
public:
  static Result<BuildState> open(const std::filesystem::path& dir);   // replays log
  Verdict check(const graph::Action&, StatCache&) const;              // UpToDate | Dirty{reason}
  Result<void> record(const ActionRecord&);                           // append + fsync policy
  Result<void> compact();                                             // rewrite log atomically
  const ActionRecord* lookup(ActionId) const noexcept;
};

struct Verdict { bool upToDate; DirtyReason reason; PathId culprit; };
```

**Dependencies:** `graph`, `fp`, `platform`.
**Complexity:** **L.**
**Testing:** the rebuild oracle (Doc 6 §6.8); crash injection (kill between log append and output commit); log corruption fuzzing.
**Reuse:** a custom append-only log, as in Ninja's `.ninja_log` and `.ninja_deps`. SQLite was considered and rejected: write amplification and fsync costs per record on Windows, and the need for compaction anyway.

---

### 4.A.5 `fp`: fingerprinting

**Responsibilities.** Content hashing (BLAKE3), fast hashing (xxh3), path normalization and relativization, the canonical serialization used for every key, and the stat cache for one build.

**Public interface.**

```
class Hasher {                                     // streaming, canonical field encoding
public:
  Hasher& field(std::string_view tag, std::span<const std::byte>);
  Hasher& field(std::string_view tag, std::string_view);
  Hasher& field(std::string_view tag, uint64_t);
  Hash256 finish() const;
};

Result<Hash256> hashFile(const std::filesystem::path&, HashMode);   // mmap for large files

class PathMapper {                                 // Doc 7 §7.6
public:
  PathMapper(std::filesystem::path sourceRoot, std::filesystem::path buildRoot,
             std::vector<std::pair<std::filesystem::path, std::string>> namedRoots);
  std::string toPortable(const std::filesystem::path&) const;   // "$SRC/include/a.h"
  std::filesystem::path fromPortable(std::string_view) const;
};

class StatCache {                                  // valid for one build only
public:
  Result<FileSig> stat(PathId);                    // memoized; batched dir enumeration
  Result<Hash256> contentHash(PathId);             // memoized, keyed by (fileId, mtime, size)
  void invalidate(PathId);
};
```

**Complexity:** **M.**
**Testing:** known-answer tests for BLAKE3 and xxh3. Path round trips with `..`, case differences, UNC paths, `\\?\` prefixes, junctions and `subst` drives. Fuzzing of path normalization.
**Reuse:** **BLAKE3** (official C implementation, CC0/Apache-2.0; SIMD and multithreaded); **xxHash** (BSD-2).

---

### 4.A.6 `cache`: local action cache

**Responsibilities.** A content-addressed store (CAS) for blobs and an action cache (AC) that maps action keys to output manifests. Restores outputs atomically. Handles eviction and integrity checks. Detailed design: Doc 7.

**Public interface.**

```
struct OutputEntry { std::string portablePath; Hash256 digest; uint64_t size; bool executable; };
struct ActionResult { std::vector<OutputEntry> outputs; std::string stdoutDigest, stderrDigest;
                      int exitCode; ToolFingerprint producer; };

class CacheBackend {
public:
  virtual ~CacheBackend() = default;
  virtual Result<std::optional<ActionResult>> getAction(const Hash256& actionKey) = 0;
  virtual Result<void> putAction(const Hash256& actionKey, const ActionResult&) = 0;
  virtual Result<bool> hasBlobs(std::span<const Hash256>) = 0;
  virtual Result<void> putBlob(const Hash256&, const std::filesystem::path& src) = 0;
  virtual Result<void> getBlob(const Hash256&, const std::filesystem::path& dst) = 0;
};

class LocalCache final : public CacheBackend { /* Doc 7 §7.3 */ };
class TieredCache final : public CacheBackend { /* local then remote, policy-driven */ };
```

**Complexity:** **L.**
**Testing:** a poisoning suite (Doc 7 §7.5), concurrent writers (two processes storing the same key), torn writes, eviction under quota, hit/miss oracle against a clean build.
**Reuse:** none for the CAS itself (it is a small amount of code). The layout follows bazel-remote's disk cache for familiarity.

---

### 4.A.7 `toolchain`: compiler abstraction (with linker abstraction, Tier B, §4.B.3)

**Responsibilities.** Discovers toolchains. Captures the environment. Fingerprints compilers. Translates **abstract compile options** into the exact argv for each compiler. Defines how each compiler reports header dependencies, how debug info is produced, and which flags affect the preprocessor, code generation and ABI.

**Key data structures.**

```
enum class CompilerFamily : uint8_t { Msvc, ClangCl, Clang, Gcc };

struct ToolFingerprint {
  Hash256      binaryHash;           // hash of the compiler driver + key DLLs/backends
  std::string  versionString;        // e.g. "19.44.35207"
  std::string  targetTriple;         // "x86_64-pc-windows-msvc"
  Hash256      envHash;              // INCLUDE, LIB, LIBPATH, PATH subset, CL, _CL_, ...
  Hash256      sdkHash;              // Windows SDK version + include dir set
};

struct CompileOptions {              // abstract, compiler-neutral
  LanguageStd  std;                  // Cxx20, Cxx23, ...
  Optimization opt;                  // None, Size, Speed, Max
  DebugInfo    debug;                // None, Embedded (/Z7), Separate (/Zi + per-obj /Fd)
  RuntimeLib   runtime;              // DynamicRelease, DynamicDebug, StaticRelease, StaticDebug
  int          iteratorDebugLevel;   // -1 = default for runtime
  std::vector<Define>     defines;
  std::vector<IncludeDir> includes;  // tagged: Project | External(system) | Toolchain
  std::vector<std::string> rawFlags; // escape hatch, appended last, part of key
  Warnings     warnings;
  bool         exceptions, rtti, permissiveMinus, utf8;
  LtoMode      lto;                  // Off, Thin(clang), Full(/GL)
};

struct CompileInvocation {
  std::vector<std::string> argv;     // final argv, deterministic order
  std::string  rspContent;           // if argv too long
  DepFormat    depFormat;            // MsvcSourceDependencies, MsvcShowIncludes, MakeDepfile
  std::vector<OutputPath> outputs;   // .obj, optional .pdb, depfile
  FlagClassBits classes;             // which classes of flags are present (pp, codegen, abi)
};
```

**Public interface.**

```
class Compiler {
public:
  virtual ~Compiler() = default;
  virtual const ToolFingerprint& fingerprint() const noexcept = 0;
  virtual CompilerFamily family() const noexcept = 0;
  virtual Result<CompileInvocation> compile(const CompileOptions&, const SourceSpec&,
                                            const OutputLayout&) const = 0;
  virtual Result<CompileInvocation> scan(const CompileOptions&, const SourceSpec&,
                                         const OutputLayout&) const = 0;   // P1689
  virtual Result<std::vector<std::filesystem::path>> parseDeps(DepFormat,
                                         std::span<const std::byte> data) const = 0;
  virtual Capabilities capabilities() const noexcept = 0;  // modules, sourceDeps, pathmap...
};

class Registry {
public:
  static Result<Registry> discover(const DiscoveryRequest&, Cache<ToolFingerprint>&);
  Result<const Compiler*> compiler(ToolchainId) const;
  Result<const Linker*>   linker(ToolchainId) const;
};
```

**Complexity:** **L** for the abstraction plus discovery.
**Testing:** golden argv tests per `CompileOptions` permutation. "Flag-class" tests: every abstract option is tagged preprocessor, codegen or ABI, and a test asserts that the key changes when it changes. Discovery tests on CI images with VS 2022 and VS 2026 Build Tools.
**Reuse:** **vswhere** (shipped with VS installer; MIT), invoked rather than linked.

---

### 4.A.8 `toolchain/msvc`: MSVC backend

**Responsibilities.** Locates VS instances (vswhere). Captures the `vcvarsall.bat` environment once per (instance, host arch, target arch, SDK version) and caches it. Maps `CompileOptions` to `cl.exe`, `LinkOptions` to `link.exe` and `lib.exe`. Handles `/sourceDependencies` (preferred) with `/showIncludes` as fallback. Applies deterministic flags. Manages PDBs. Detailed design: Doc 8.

**Key decisions:**
- **Environment capture:** run `cmd /d /s /c ""<vcvarsall.bat>" x64 <sdk> -vcvars_ver=<ver> && set"` once, parse it, and diff it against the parent environment. Store the result in `.cmakeplus/toolchains/<fp>.bin`. Never run vcvars per build [Estimated: vcvarsall takes about 1–3 s, which is why caching matters].
- **Dependency output:** `/sourceDependencies <file>.json` (VS 2019 16.7+, [docs](https://learn.microsoft.com/cpp/build/reference/sourcedependencies)). It writes structured JSON to a file, so parsing is robust and it does not depend on the localized `/showIncludes` prefix. Fallback: `/showIncludes` with the locale prefix detected at discovery (compile a probe with a known include and learn the prefix, as CMake does).
- **Debug info default:** `/Z7` (D5). `/Zi` is allowed with `/Fd<obj>.pdb` per object; `/ZI` (Edit and Continue) is allowed but marks the action non-cacheable.
- **`/FS`** is required only when several `cl` processes share one PDB, which never happens under our defaults. If the user forces a shared PDB, `/FS` is added and caching is disabled for those actions.

**Interface:** `class MsvcCompiler final : public Compiler`, `class MsvcLinker final : public Linker`, `class MsvcDiscovery`.
**Complexity:** **L.**
**Testing:** matrix CI over VS 2022 (17.x latest) and the current VS release, x64 host and x64/arm64 targets. Locale tests for `/showIncludes` (an English and a non-English VS language pack). Determinism tests (Doc 8 §8.5).
**Reuse:** vswhere; Ninja's `msvc_helper` logic as a reference for `/showIncludes` parsing.

---

### 4.A.9 `pkg/vcpkg`: vcpkg integration

**Responsibilities.** Generates or validates `vcpkg.json`. Derives the triplet. Invokes `vcpkg install` with controlled concurrency. Reads the installed tree. Resolves packages to usage requirements through CPS, the CMake probe and pkg-config. Caches the results by ABI hash. Checks compatibility. Detailed design: Doc 9.

**Public interface.**

```
struct PackageRequest { std::string port; std::vector<std::string> features;
                        std::vector<std::string> cmakeTargets; /* optional override */ };

struct ResolvedUsage {                       // per package, per configuration
  std::vector<std::filesystem::path> includeDirs;
  std::vector<Define> defines;
  std::vector<std::string> compileOptions;
  std::vector<LinkItem> linkItems;           // libraries, frameworks, system libs, in order
  std::vector<std::filesystem::path> runtimeDlls;   // to copy next to executables
  ProvenanceKind provenance;                 // Cps | CmakeProbe | PkgConfig | Manual
  CompatInfo compat;                         // RuntimeLibrary, IDL, toolset version seen
};

class VcpkgProvider final : public pkg::PackageProvider {
public:
  Result<InstallPlan>   plan(const ManifestDeps&, const TripletSpec&);
  Result<InstallResult> install(const InstallPlan&, const InstallOptions&, CancellationToken);
  Result<std::map<std::string, PerConfig<ResolvedUsage>>>
                        resolve(const InstallResult&, std::span<const PackageRequest>);
};
```

**Complexity:** **XL** (the top risk).
**Testing:** a top-50-ports corpus test (spike S2). For each port: resolve, compile and link a probe program in Debug and Release, and run it. Results are compared against CMake's own consumption, with a diff of include, define and link sets.
**Reuse:** the vcpkg CLI (invoked, never linked). CMake (invoked by the probe). pkgconf's parsing logic as a reference.

---

## Tier B: moderate specification

### 4.B.1 `manifest`: configuration parser

**Responsibilities.** Parses TOML into a typed, location-annotated AST. Validates against the schema (Doc 10). Evaluates conditionals (`[target.x.'cfg(...)']`). Resolves workspace members and the format version. Emits precise diagnostics.
**Interface:**
```
Result<ManifestSet> loadWorkspace(const std::filesystem::path& root, const LoadOptions&);
Result<EvaluatedManifest> evaluate(const ManifestSet&, const EvalContext&);  // platform, config, toolchain
```
**Data:** `SourceLoc { FileId file; uint32_t line, col; }` on every value. `CfgExpr` is a small expression AST (`all`, `any`, `not`, `key = "value"`), with no variables and no loops.
**Complexity:** **M.** **Testing:** schema conformance suite, golden diagnostics, fuzzing (libFuzzer on clang-cl and Linux clang). **Reuse:** **toml++** (MIT, header-only, C++17, keeps source positions) is preferred over toml11 because of its source-region support and speed.

### 4.B.2 `model`: project model

**Responsibilities.** Builds targets, configurations and toolchain bindings from the evaluated manifests and resolved packages. Propagates usage requirements through PUBLIC, PRIVATE and INTERFACE edges with the transitive closure rules from Doc 10 §10.4. Expands globs. Checks ODR-level consistency (runtime library, IDL, standard version) across the target graph.
**Interface:**
```
Result<ProjectModel> buildModel(const EvaluatedManifest&, const pkg::ResolvedSet&,
                                const toolchain::Registry&, const BuildRequest&);
struct EffectiveTarget { TargetId id; CompileOptions compile; LinkOptions link;
                         std::vector<SourceSpec> sources; std::vector<TargetId> linkDeps; };
```
**Complexity:** **M.** **Testing:** propagation property tests (a diamond dependency yields no duplicate link items, in deterministic order); golden models. **Reuse:** none.

### 4.B.3 Linker abstraction (inside `toolchain`)

**Responsibilities.** `LinkOptions` → argv and response file for link.exe, lld-link, `ld` via the compiler driver, and `lib.exe`/`llvm-ar`/`ar`. Covers link-strategy policy (incremental, FASTLINK, LTCG, ICF and REF), import-library and `.exp` outputs, PDB naming, and runtime-DLL copy actions.
```
class Linker {
public:
  virtual Result<LinkInvocation> link(const LinkOptions&, const LinkInputs&, const OutputLayout&) const = 0;
  virtual Result<LinkInvocation> archive(const ArchiveOptions&, const LinkInputs&, const OutputLayout&) const = 0;
  virtual const ToolFingerprint& fingerprint() const noexcept = 0;
};
```
**Complexity:** **M.** **Testing:** golden argv tests; link-strategy matrix benchmarks (Doc 13, scenario L).

### 4.B.4 `platform`: platform abstraction

**Responsibilities.** Files (atomic write: temp file in the same directory, then `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` / `rename` + `fsync(dir)`). Bulk directory enumeration. File IDs. Process spawning with Job Objects. Memory and CPU queries. Long-path handling (`\\?\`). Console and VT output. Named semaphores (jobserver).
**Interface:** free functions and small RAII types (`UniqueHandle`, `MappedFile`, `JobObject`, `TempFile`). No virtual dispatch: platform selection is compile-time (`platform/win32/`, `platform/posix/`).
**Complexity:** **M.** **Testing:** per-platform integration tests; long-path tests; tests on a ReFS Dev Drive in CI if a runner allows it.

### 4.B.5 GCC and Clang backends

**Responsibilities.** GCC and Clang compile and link argv mapping. Dependency output through `-MD -MF <file>` (Makefile depfile). P1689 scanning through `clang-scan-deps -format=p1689` and GCC `-fdeps-format=p1689r5`. Determinism through `-ffile-prefix-map=`. `clang-cl` reuses the MSVC option mapping with a Clang identity and adds `/clang:` passthroughs.
**Complexity:** **M** each, after MSVC exists. **Testing:** the Linux CI matrix (GCC 14/15, Clang 19+).

### 4.B.6 `profile`: profiler

**Responsibilities.** Records per-action timings, the critical path, queue wait, and cache hit or miss (with the reason). Exports Chrome trace JSON (`chrome://tracing` / Perfetto). Optional per-TU header cost via MSVC `/d1reportTime` or Clang `-ftime-trace` (opt-in, not cached). `cmakeplus report` summarizes the top-N slowest TUs, the most expensive headers and the critical-path chain.
**Complexity:** **M.** **Reuse:** ninjatracing as a format reference; ClangBuildAnalyzer ideas.

---

## Tier C: brief

### 4.C.1 `cli`
Subcommands: `init`, `build`, `clean`, `test`, `run`, `explain <path>`, `graph`, `doctor`, `cache {stats,gc,verify}`, `deps {install,update,why}`, `export {compile-db,vscode,vs}`, `report`. Hand-written argument parsing over a small table, or **CLI11** (BSD-3). Exit codes are documented. **S–M.**

### 4.C.2 `diag`
Structured `Error { Code code; std::string message; std::vector<Note> notes; std::optional<SourceLoc> loc; }`. Rendering is rustc-style, with source snippets for manifest errors. Logging is leveled, has per-module categories and a JSON-lines option. **S.** **Reuse:** `std::format`, or **{fmt}** if `std::print`/`std::format` gaps bite (Doc 11 §11.6).

### 4.C.3 `pkg` (provider interface)
`PackageProvider` interface. Readers for CPS (JSON), the CMake probe driver, and pkg-config (a `.pc` parser with variable expansion). **M.**

### 4.C.4 `cache/reapi`
A REAPI v2 cache-only client: `ActionCache.GetActionResult` / `UpdateActionResult` and `ContentAddressableStorage.FindMissingBlobs` / `BatchUpdateBlobs` / `BatchReadBlobs` / ByteStream. Transport: gRPC (heavy) or **the HTTP/1.1 cache protocol used by bazel-remote** (`/ac/<hash>`, `/cas/<hash>`) as the v1 transport, which is far simpler on Windows. **M.**

### 4.C.5 `testrun`
Runs test executables declared as `type = "test"` targets. Parallel, with timeouts, a JUnit XML report, sharding, and a Catch2/doctest/GoogleTest list-tests integration for per-case parallelism (post-1.0). **M.**

### 4.C.6 `export`
`compile_commands.json` (always, atomically, after planning). VS Code `c_cpp_properties.json` is optional (clangd prefers the compile DB). For Visual Studio: an "Open Folder" `launch.vs.json` / `tasks.vs.json` generator (v1). A `.sln`/`.vcxproj` "makefile project" wrapper is post-1.0. **M.**

---

## 4.T Cross-cutting test approach

| Kind | Applies to | Tooling |
|---|---|---|
| Unit | All modules | **Catch2 v3** (BSL-1.0) or **doctest** (MIT). Catch2 is preferred for generators (property tests) and benchmarks. |
| Property-based | `graph`, `sched`, `model` propagation, `fp` path mapping | Catch2 generators + a small shrinker; or **RapidCheck** (BSD-2) |
| Fuzzing | `manifest`, depfile and `/sourceDependencies` parsers, P1689 parser, `graph::deserialize`, build log replay, pkg-config parser | libFuzzer (clang/clang-cl), with seed corpora in the repo; 10 min per target per nightly run |
| Integration | End-to-end example projects | A Python or C++ driver, golden outputs |
| Rebuild oracle | `state`, `cache`, `graph` | Doc 6 §6.8 |
| Benchmarks | `fp`, `state` load, graph load, the no-op path | Catch2 BENCHMARK + Doc 13 harness |
