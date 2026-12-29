// Project model: targets with effective compile and link options for one
// configuration, after usage-requirement propagation (Doc 4 §4.B.2, Doc 10 §10.4).
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/manifest/manifest.hpp>
#include <windhover/pkg/probe.hpp>
#include <windhover/model/modules.hpp>
#include <windhover/toolchain/toolchain.hpp>

#include <cstdint>
#include <optional>
#include <map>
#include <set>
#include <filesystem>
#include <string>
#include <vector>

namespace windhover::model {

using diag::Result;

struct TargetId {
    std::uint32_t v = UINT32_MAX;
    friend bool operator==(TargetId, TargetId) = default;
    friend auto operator<=>(TargetId, TargetId) = default;
};

// ObjectLibrary: no file of its own; its objects go into every target that lists it in its deps.
enum class TargetKind : std::uint8_t { Executable, StaticLibrary, SharedLibrary, ObjectLibrary };

struct SourceFile {
    std::string path;     // absolute, normalized, '/'-separated
    std::string relPath;  // relative to the project root (for object naming)
    toolchain::Language language = toolchain::Language::Cxx;
    bool unityExcluded = false;  // listed in unity_exclude: always compiled on its own
    std::optional<std::size_t> projectPch{};  // uses this one of ProjectModel::projectPchs instead of the target's
    bool pchExcluded = false;    // [defaults] std_pch: a macro must come before its standard headers
    std::optional<ModuleUnit> module{};  // takes part in C++20 modules (findModules)
};

// How `wind test` runs a test target (from [target.X.test]).
struct TestSpec {
    static constexpr std::int64_t kDefaultTimeoutSeconds = 1500;  // CTest's default
    std::vector<std::string> args;
    std::int64_t timeoutSeconds = kDefaultTimeoutSeconds;
    std::string workingDir;  // absolute; defaults to the project root
    std::vector<std::string> labels;
    bool parallelCases = false;
    std::optional<std::vector<std::string>> inputs;  // absolute files and folders
    friend bool operator==(const TestSpec&, const TestSpec&) = default;
};

// One generator step, resolved (Doc 10 §10.6).
struct GenerateAction {
    std::string name;
    std::string tool;                    // absolute program path; empty when toolTarget is set;
                                         // "__configure": this binary ([[configure]])
    std::optional<TargetId> toolTarget;  // a host_tool executable of this build
    // Arguments with placeholders substituted. ${out:x} becomes the staging
    // path <genDir>/.new/x; the executor's wrapper moves staged files into
    // place, keeping unchanged ones untouched (write-if-changed, restat).
    std::vector<std::string> args;
    std::vector<std::string> inputs;   // absolute: ${in:} files and the tool's extra_inputs
    std::vector<std::string> outputs;  // absolute final paths under genDir
    bool restat = true;
    bool cacheable = false;  // cacheable = true: may be stored in Windhover's own cache
    std::string runtimeDir;  // runtime_dir: the outputs are also copied here, next to the program
};

struct Target {
    TargetId id;
    std::string name;
    TargetKind kind = TargetKind::Executable;
    bool componentLibrary = false;  // a static library built as a shared one (component builds)
    bool exportAll = false;  // Windows: a static library built as a DLL (link_mode = "component")
    std::string outputName;
    diag::SourceLoc loc;
    std::vector<SourceFile> sources;          // sorted by path
    toolchain::CompileOptions compile;        // language-neutral part; language set per source
    toolchain::LinkOptions link;              // only for executables and shared libraries
    std::vector<TargetId> directDeps;         // deps + public_deps, declaration order
    std::vector<TargetId> linkDeps;           // libraries to link, each after its dependents
    std::vector<std::string> linkLibraries;   // raw items such as "user32.lib" or "m"
    std::optional<TestSpec> test;             // set for type = "test" (kind is Executable)
    std::string genDir;                       // absolute out/<cfg>/gen/<name>
    std::vector<GenerateAction> generates;
    // Generated headers compiles must wait for (order-only): this target's own
    // and those its dependencies publish (public_headers).
    std::vector<std::string> genHeaderDeps;
    // Folders to deploy runtime DLLs from after linking (Windows; package bin
    // folders of the usage variants this target links, Doc 9 §9.6.1).
    std::vector<std::string> runtimeSearchDirs;
    // Precompiled header (Doc 8 §8.6): the header, and the target that builds
    // it (this one, or the one named by pch_reuse_from).
    struct Pch {
        std::string header;  // absolute; empty for std_pch
        TargetId owner;
        // std_pch (Doc 18 L6): the standard headers the target's C++ sources
        // include, sorted; the precompiled header includes these instead.
        std::vector<std::string> stdHeaders;
        std::vector<std::string> quietMacros{};  // sorted; see quietMacros()
    };
    std::optional<Pch> pch;
    bool projectPch = false;  // project_pch, on top of std_pch
    bool importStd = false;  // import_std: compiles may `import std;` (Doc 18 L7)
};

struct ResolvedConfig {
    std::string name;
    manifest::Optimize optimize = manifest::Optimize::None;
    manifest::DebugInfo debugInfo = manifest::DebugInfo::Embedded;
    manifest::Runtime runtime = manifest::Runtime::DynamicDebug;
    manifest::Determinism determinism = manifest::Determinism::Off;
    std::vector<std::string> defines;
    bool unity = false;          // unity builds (Doc 8 §8.7), off unless the config enables them
    std::optional<unsigned> unityBatch;  // average sources per unity chunk; unset: by project size
    // link_mode = "component" (Doc 19 P8): static libraries become shared
    // ones, and consumers relink only when an interface changes.
    bool component = false;
    // link_mode = "auto": `component` where many programs use one library.
    bool componentAuto = false;
    manifest::Lto lto = manifest::Lto::Off;
    bool ltoTests = false;  // link test programs with LTO too
    bool fastCodegen = false;
    bool functionEdits = false;  // compile only the functions that an edit changed
};

// A precompiled header of project headers (chooseProjectPchs), shared by the
// sources that name it, of any target.
struct ProjectPch {
    std::string name;                    // of its folder: a hash of what it is
    std::vector<std::string> stdHeaders;
    std::vector<std::string> roots;      // absolute, included in this order after them
    std::vector<std::string> quietMacros;
    std::vector<std::string> genHeaderDeps;
    toolchain::CompileOptions compile;
    std::optional<std::size_t> base{};   // adds to that one of ProjectModel::projectPchs, before it
};

// Inline functions and template instantiations that only one object of a link
// defines (`windhover share`), as functionHash() of their symbols, by object
// path relative to the build folder.
struct SharedFunctions {
    std::map<std::string, std::vector<std::uint64_t>> owned;  // what an object defines for the others
    std::map<std::string, std::vector<std::uint64_t>> kept;   // shared ones that an object needs a copy of
};

struct ProjectModel {
    std::string projectName;
    std::filesystem::path root;  // directory containing windhover.toml
    ResolvedConfig config;
    std::vector<Target> targets;  // dependencies before dependents (stable)
    std::vector<ProjectPch> projectPchs;
    // Sources read for module declarations and imports, with ModuleUnit::text(). An
    // edit that changes one needs a new plan.
    std::vector<std::pair<std::string, std::string>> moduleScans{};
    std::vector<std::string> globDirs;  // absolute directories listed while globbing
    fp::Hash256 packagesKey;            // PackageSet::key of the packages used (zero if none)
    std::string compilerLauncher;       // [cache] backend program (absolute), or empty
    bool ownCache = false;              // [cache] backend = "windhover" (Doc 7)
    std::string cacheRemote;            // its [cache] remote (http(s) URL), or empty
    bool cacheRemoteWritable = false;   // this machine uploads to it ([cache] mode, CI)
    bool cachePortable = false;         // keys and outputs relative to the root (Doc 7 §7.6)
    // [cache] remote: environment for the launcher (SCCACHE_* / CCACHE_*), sorted.
    std::vector<std::pair<std::string, std::string>> launcherEnv;
    // Unity builds: sources being worked on, compiled on their own (Doc 18 L5).
    // Set by the caller (it depends on build state, not on the manifest).
    std::set<std::string> unityIsolated;  // absolute paths
    SharedFunctions sharedFunctions{};  // set by the caller too
};

// Config names in default order: the first declared config is the default,
// then the built-in "debug" and "release" if they were not declared.
[[nodiscard]] std::vector<std::string> configNames(const manifest::Manifest& m);

// [cache] remote (Doc 18 L2, Doc 7 §7.10): whether this machine writes to the
// shared cache. mode = "auto" writes on CI (CI, TF_BUILD or JENKINS_URL set)
// and only reads elsewhere; WINDHOVER_CACHE_MODE=read-only|read-write overrides.
[[nodiscard]] bool cacheRemoteWritable(manifest::CacheMode mode);
// The environment that points the launcher at `c.remote` (empty without one).
// `root` is the project root, used as the base directory so that keys do not
// depend on where the checkout lives.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> cacheEnvironment(const manifest::CacheSettings& c,
                                                                              const std::filesystem::path& root,
                                                                              bool writable);

// A build for another platform is called "android-arm64/debug", which is also its
// folder under out/: the config without the platform, and the platform ("" for this machine).
[[nodiscard]] std::string_view configBase(std::string_view name) noexcept;
// `wind tune` builds "<config>" as "tune/<config>": for this machine, in a folder of its own.
inline constexpr std::string_view kTunePlatform = "tune";
[[nodiscard]] std::string_view configPlatform(std::string_view name) noexcept;

[[nodiscard]] Result<ResolvedConfig> resolveConfig(const manifest::Manifest& m, std::string_view name);

// Builds the model for one configuration. Warnings (W0301) go to `diags`;
// errors are returned (and also added to `diags`, so the caller can render all).
// `packages` resolves the targets' `packages`/`public_packages` references
// (Doc 9 §9.6); it may be null when no target uses packages.
// `keepStatic`: link_mode = "auto" did not link with shared libraries here.
[[nodiscard]] Result<ProjectModel> buildModel(const manifest::Manifest& m, const toolchain::Toolchain& tc,
                                              std::string_view configName, diag::Diagnostics& diags,
                                              const pkg::PackageSet* packages = nullptr, bool keepStatic = false);

[[nodiscard]] std::string_view toString(TargetKind k) noexcept;

}  // namespace windhover::model
