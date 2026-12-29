// The CMake run behind `wind import` (import_configure.cpp).
#pragma once

#include "cli.hpp"

namespace windhover::cli {

// The folder with the CMakeLists.txt of the project in `dir`.
[[nodiscard]] std::optional<std::filesystem::path> findCmakeProject(const std::filesystem::path& dir);

struct ConfiguredBuild {
    std::filesystem::path dir;
    std::optional<platform::Environment> env;  // to build in it: with Visual Studio's variables
};

// Configures `source` and returns the build folder: <root>/.windhover-import, or one the
// project already has. `custom`: CMake options to use instead of choosing them.
// nullopt after reporting an error.
[[nodiscard]] std::optional<ConfiguredBuild> configureForImport(Session& s, const std::filesystem::path& source,
                                                                const std::filesystem::path& root,
                                                                const std::optional<std::vector<std::string>>& custom);

// Makes the sources and headers that a configured build generates, without compiling the
// project. Only Ninja can do that: with other generators, `wholeBuild` allows building it all.
void generateForImport(const ConfiguredBuild& build, bool wholeBuild);

}  // namespace windhover::cli
