// Project model: targets with effective compile and link options for one
// configuration, after usage-requirement propagation (Doc 4 §4.B.2, Doc 10 §10.4).
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/manifest/manifest.hpp>
#include <cmakeplus/toolchain/toolchain.hpp>

#include <cstdint>
#include <optional>
#include <filesystem>
#include <string>
#include <vector>

namespace cmakeplus::model {

using diag::Result;

struct TargetId {
    std::uint32_t v = UINT32_MAX;
    friend bool operator==(TargetId, TargetId) = default;
    friend auto operator<=>(TargetId, TargetId) = default;
};

enum class TargetKind : std::uint8_t { Executable, StaticLibrary, SharedLibrary };

struct SourceFile {
    std::string path;     // absolute, normalized, '/'-separated
    std::string relPath;  // relative to the project root (for object naming)
    toolchain::Language language = toolchain::Language::Cxx;
};

// How `cmakeplus test` runs a test target (from [target.X.test]).
struct TestSpec {
    static constexpr std::int64_t kDefaultTimeoutSeconds = 1500;  // CTest's default
    std::vector<std::string> args;
    std::int64_t timeoutSeconds = kDefaultTimeoutSeconds;
    std::string workingDir;  // absolute; defaults to the project root
    std::vector<std::string> labels;
    friend bool operator==(const TestSpec&, const TestSpec&) = default;
};

struct Target {
    TargetId id;
    std::string name;
    TargetKind kind = TargetKind::Executable;
    std::string outputName;
    diag::SourceLoc loc;
    std::vector<SourceFile> sources;          // sorted by path
    toolchain::CompileOptions compile;        // language-neutral part; language set per source
    toolchain::LinkOptions link;              // only for executables and shared libraries
    std::vector<TargetId> directDeps;         // deps + public_deps, declaration order
    std::vector<TargetId> linkDeps;           // libraries to link, each after its dependents
    std::vector<std::string> linkLibraries;   // raw items such as "user32.lib" or "m"
    std::optional<TestSpec> test;             // set for type = "test" (kind is Executable)
};

struct ResolvedConfig {
    std::string name;
    manifest::Optimize optimize = manifest::Optimize::None;
    manifest::DebugInfo debugInfo = manifest::DebugInfo::Embedded;
    manifest::Runtime runtime = manifest::Runtime::DynamicDebug;
    manifest::Determinism determinism = manifest::Determinism::Off;
    std::vector<std::string> defines;
};

struct ProjectModel {
    std::string projectName;
    std::filesystem::path root;  // directory containing cmakeplus.toml
    ResolvedConfig config;
    std::vector<Target> targets;  // dependencies before dependents (stable)
    std::vector<std::string> globDirs;  // absolute directories listed while globbing
};

// Config names in default order: the first declared config is the default,
// then the built-in "debug" and "release" if they were not declared.
[[nodiscard]] std::vector<std::string> configNames(const manifest::Manifest& m);

[[nodiscard]] Result<ResolvedConfig> resolveConfig(const manifest::Manifest& m, std::string_view name);

// Builds the model for one configuration. Warnings (W0301) go to `diags`;
// errors are returned (and also added to `diags`, so the caller can render all).
[[nodiscard]] Result<ProjectModel> buildModel(const manifest::Manifest& m, const toolchain::Toolchain& tc,
                                              std::string_view configName, diag::Diagnostics& diags);

[[nodiscard]] std::string_view toString(TargetKind k) noexcept;

}  // namespace cmakeplus::model
