// System libraries described by pkg-config modules: [dependencies] x = { pkg_config = [...] }.
#pragma once

#include <cmakeplus/pkg/probe.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::pkg {

// The usage in the output of `pkg-config --cflags --libs`.
[[nodiscard]] PackageUsage parsePkgConfig(std::string_view output);

// Resolves the references among `refs` whose dependency has pkg_config and
// whose `platform` matches; the others are left to vcpkg. Errors: E3115 (a
// module is missing), E3116 (pkg-config not found).
[[nodiscard]] diag::Result<std::vector<ResolvedRef>> resolvePkgConfig(const manifest::Manifest& m,
                                                                      const std::vector<std::string>& refs,
                                                                      const manifest::CfgContext& ctx,
                                                                      const toolchain::PackageBuildInfo& tool);

}  // namespace cmakeplus::pkg
