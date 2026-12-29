// `wind import` (Doc 10 §10.12): a draft
// windhover.toml from the CMake File API reply of a configured build tree.
#pragma once

#include <windhover/fp/glob.hpp>
#include <windhover/pkg/fileapi.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace windhover::exporter {

// One CTest test (add_test) whose program is a target of the project.
struct ImportedTest {
    std::string target, name;  // CMake target name, test name
    std::vector<std::string> args, labels;
    double timeout = 0;                        // seconds; 0 = none
    std::vector<std::string> otherProperties;  // set_tests_properties Windhover can't express ("ENVIRONMENT")
    std::string workingDir;                    // WORKING_DIRECTORY; empty: CTest's default, the build folder
    bool discovered = false;                   // gtest_discover_tests(), catch_discover_tests(): a CTest test per case
};

struct CmakeImportOptions {
    std::filesystem::path root;               // the manifest's folder; empty: the CMake source folder
    std::vector<ImportedTest> tests;          // from the CTestTestfile.cmake files
    std::vector<std::string> foreignTests;    // "name (program)": tests that run something else
    std::string compilerCxxStandard;          // the compiler's default C++ standard ("17"); empty: unknown
    std::string again;                        // the command that makes the build folder again; empty: none
    bool msvc = false;                        // CMake used cl or clang-cl
};

struct CmakeImport {
    std::string toml;                // the draft manifest
    std::vector<std::string> todos;  // what needs a human (also written into the TOML as comments)
    std::size_t targets = 0;         // targets written
};

[[nodiscard]] CmakeImport importCmake(const pkg::fileapi::Codemodel& cm, const CmakeImportOptions& opts);

// A CMake target name as a Windhover target name (letters, digits, '_', '-').
[[nodiscard]] std::string windhoverTargetName(std::string_view cmakeName);

// Collapses a sorted list of '/'-separated source paths (relative to `root`)
// into globs where a glob matches exactly those files (Doc 10 §10.12).
[[nodiscard]] std::vector<std::string> collapseToGlobs(const std::filesystem::path& root,
                                                       std::vector<std::string> files,
                                                       fp::DirListings* listings = nullptr);

}  // namespace windhover::exporter
