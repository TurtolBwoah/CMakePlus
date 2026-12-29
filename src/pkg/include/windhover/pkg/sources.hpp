// Libraries from Conan and NuGet: [dependencies] x = { conan = "zlib/1.3.1" } or { nuget = "Id/1.2.3" }.
#pragma once

#include <windhover/pkg/json.hpp>
#include <windhover/pkg/probe.hpp>

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::pkg {

struct SourceRequest {
    std::filesystem::path root;
    const manifest::Manifest* manifest = nullptr;
    std::vector<std::string> refs;  // from referencedPackages
    manifest::CfgContext ctx;
    toolchain::PackageBuildInfo tool;
    manifest::Linkage crt = manifest::Linkage::Dynamic;  // MSVC's C runtime
    bool force = false;
    bool verbose = false;
};

struct SourceResult {
    std::vector<ResolvedRef> refs;
    bool ran = false;  // something was installed
};

// The key in [dependencies] for a package of Conan or NuGet: "Microsoft.Web.WebView2" -> "microsoft-web-webview2".
[[nodiscard]] std::string dependencyKey(std::string_view package);

// ---- Conan

// Installs every `conan` dependency for debug and release, and resolves the references to them.
// Nothing runs while the manifest, the profile and the installed files are the same. E3117, E3118, E3110.
[[nodiscard]] diag::Result<SourceResult> resolveConan(const SourceRequest& req);
// The newest version of a package in the user's Conan remotes.
[[nodiscard]] diag::Result<std::string> latestConan(const std::string& name, const std::filesystem::path& root);
// What `package` (or one component of it) adds, from the output of `conan install --format=json`.
[[nodiscard]] diag::Result<PackageUsage> conanUsage(const json::Value& install, std::string_view package, std::string_view component,
                                                    bool msvc);

// ---- NuGet

// Downloads every `nuget` dependency and what it needs from nuget.org, and resolves the references to them with
// MSBuild, which reads the packages' .props and .targets files. MSVC and clang-cl only. E3119.
[[nodiscard]] diag::Result<SourceResult> resolveNuget(const SourceRequest& req);
// The newest version that is not a prerelease.
[[nodiscard]] diag::Result<std::string> latestNuget(const std::string& id);
// "1.87" -> "1.87.0", "1.2.3.0+build" -> "1.2.3": the form that nuget.org's addresses use.
[[nodiscard]] std::string nugetVersion(std::string_view version);
[[nodiscard]] bool nugetVersionLess(std::string_view a, std::string_view b);
// The packages that a .nuspec names for C++ projects: id -> lowest version.
[[nodiscard]] std::map<std::string, std::string> nugetDependencies(std::string_view nuspec);
// The usage in the items that MSBuild printed for the generated project.
[[nodiscard]] diag::Result<PackageUsage> nugetUsage(std::string_view msbuildOutput);

}  // namespace windhover::pkg
