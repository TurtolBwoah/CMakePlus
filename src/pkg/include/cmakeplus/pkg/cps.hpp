// Common Package Specification reader (Doc 9 §9.6 step 2): a package that
// installs <name>.cps is consumed directly, without the CMake probe.
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/pkg/probe.hpp>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::pkg {

// .cps files a port installed (share/cps and lib/cps, from vcpkg's
// info/<port>_*_<triplet>.list), absolute.
[[nodiscard]] std::vector<std::filesystem::path> cpsFiles(const std::filesystem::path& installRoot,
                                                          std::string_view port, std::string_view triplet);

// Resolves components of the package described by `cpsFile`: `components`
// (empty = the package's default_components, else all of them), with
// their transitive `requires`, which may name components of other packages
// found as <package>.cps next to it. Debug and Release use the matching
// `configurations` entries. E3120 for malformed or unresolvable files.
[[nodiscard]] diag::Result<ResolvedRef> resolveCps(const std::filesystem::path& cpsFile,
                                                   const std::vector<std::string>& components, bool windows);

}  // namespace cmakeplus::pkg
