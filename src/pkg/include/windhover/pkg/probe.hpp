// Mapping installed vcpkg packages to compile and link flags (Doc 9 §9.6):
// one CMake configure of a generated probe project, read back through the
// CMake File API, cached by the set of installed package ABI hashes.
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/manifest/manifest.hpp>
#include <windhover/pkg/vcpkg.hpp>
#include <windhover/toolchain/toolchain.hpp>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace windhover::pkg {

// What consuming a package adds to a target, for one imported configuration.
struct PackageUsage {
    std::vector<std::string> includes;        // absolute; always external (-isystem, /external:I)
    std::vector<std::string> defines;         // "NAME" or "NAME=VALUE"
    std::vector<std::string> compileOptions;  // after baseline subtraction
    std::vector<std::string> linkItems;       // libraries and link flags, in link order
    std::vector<std::string> runtimeDlls;     // absolute (DLL triplets on Windows)
    friend bool operator==(const PackageUsage&, const PackageUsage&) = default;
};

// One package reference as written in `packages` ("fmt", "catch2::Catch2WithMain").
struct ResolvedRef {
    std::string ref;                        // normalized: "port" or "port::Selector" (no "pkg:")
    std::string port;
    std::vector<std::string> cmakeTargets;  // the CMake targets consumed ("fmt::fmt")
    std::string how;                        // "usage block 1", "targets override", "config packages", "manual", "prebuilt", "conan"
    PackageUsage debug, release;
    friend bool operator==(const ResolvedRef&, const ResolvedRef&) = default;
};

struct PackageSet {
    std::vector<ResolvedRef> refs;  // sorted by ref
    fp::Hash256 key;                // changes whenever any usage may have changed
    bool releaseOnly = false;       // [vcpkg] release_in_debug: Debug uses the release usage
    std::vector<std::string> releaseInDebug;  // ports with release_in_debug = true
    std::string debugBinDir, releaseBinDir;   // the triplet's debug/bin and bin (runtime DLLs)

    [[nodiscard]] const ResolvedRef* find(std::string_view ref) const;
    // The usage to use for `ref` in a configuration (debugRuntime: the config
    // uses a debug runtime, so it consumes the Debug variant).
    [[nodiscard]] const PackageUsage* usage(std::string_view ref, bool debugRuntime) const;
    // The folder the runtime DLLs of that usage variant live in.
    [[nodiscard]] const std::string& binDir(std::string_view ref, bool debugRuntime) const;
};

// "pkg:fmt" -> "fmt"; "catch2::Catch2WithMain" stays.
[[nodiscard]] std::string normalizeRef(std::string_view ref);

// Every package reference used by the manifest's targets (including [[when]]
// blocks), normalized, sorted and unique.
[[nodiscard]] std::vector<std::string> referencedPackages(const manifest::Manifest& m);

// --- building blocks (exposed for tests)

// Alternative blocks of a port's `usage` file: the CMake commands, grouped;
// prose or comments between commands start a new block (Doc 9 §9.6 step 1.3).
[[nodiscard]] std::vector<std::vector<std::string>> parseUsageBlocks(std::string_view usageText);

// CMake config package names a port installed, from vcpkg's
// info/<port>_<version>_<triplet>.list.
[[nodiscard]] std::vector<std::string> configPackages(const std::filesystem::path& installRoot, std::string_view port,
                                                      std::string_view triplet);

// Splits a command-line fragment from the File API into arguments (double
// quotes group, backslashes are literal).
[[nodiscard]] std::vector<std::string> splitFragment(std::string_view fragment);

struct ProbeRequest {
    std::filesystem::path root;
    const manifest::Manifest* manifest = nullptr;
    InstallResult install;
    toolchain::PackageBuildInfo tool;
    std::vector<std::pair<std::string, std::string>> toolEnv;  // the toolchain's environment (MSVC)
    std::filesystem::path ninja;                                // CMAKE_MAKE_PROGRAM
    std::vector<std::string> refs;                              // from referencedPackages
    bool verbose = false;
};

// Resolves every reference: [dependencies.X.manual] directly, everything
// else through the probe (cached in .windhover/probe/<setHash>/).
// Errors: E3110 (named target missing), E3111 (nothing resolved), E3112
// (probe configure failed), E3113 (cmake not found).
[[nodiscard]] diag::Result<PackageSet> resolvePackages(const ProbeRequest& req);

// Resolves the references among `refs` whose dependency is `prebuilt` and whose
// `platform` matches; paths are relative to `root`. Nothing is run or installed.
[[nodiscard]] std::vector<ResolvedRef> resolvePrebuilt(const manifest::Manifest& m, const std::vector<std::string>& refs,
                                                       const manifest::CfgContext& ctx, const std::filesystem::path& root);

// Text form of a PackageSet (the probe cache file) and back.
[[nodiscard]] std::string serialize(const PackageSet& s);
[[nodiscard]] std::optional<PackageSet> deserialize(std::string_view text);

}  // namespace windhover::pkg
