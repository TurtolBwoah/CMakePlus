// Reader for the CMake File API (codemodel-v2 and cache-v2 replies), shared by
// the vcpkg probe (Doc 9 §9.6) and `wind import` (Doc 10 §10.12).
#pragma once

#include <windhover/diag/error.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace windhover::pkg::fileapi {

// Where a value came from: the CMake command (and its file and line) of its
// backtrace. All empty when the reply has no backtrace for it.
struct Origin {
    std::string command;  // "target_include_directories", "target_link_libraries", ...
    std::string file;     // as in the reply (relative to the top source folder when inside it)
    int line = 0;
};

struct Item {
    std::string value;  // include path, "NAME[=VALUE]" define, or command-line fragment
    Origin origin;
    bool isSystem = false;  // includes only
};

struct CompileGroup {
    std::string language;  // "CXX", "C", ...
    std::string standard;  // languageStandard.standard ("20"), "" when absent
    std::vector<Item> fragments, includes, defines;
    std::vector<std::size_t> sources;  // indexes into Target::sources
};

struct Source {
    std::string path;  // relative to the top source folder when inside it, else absolute
    bool generated = false;
    int compileGroup = -1;  // -1: not compiled (headers, ...)
};

struct LinkFragment {
    std::string fragment;
    std::string role;  // "flags", "libraries", "libraryPath", "frameworkPath"
    Origin origin;
};

struct Target {
    std::string id, name, type;  // type: EXECUTABLE, STATIC_LIBRARY, SHARED_LIBRARY, ...
    std::string sourceDir;       // paths.source (relative to the top source folder)
    std::vector<std::string> artifacts;     // relative to the top build folder when inside it
    std::vector<std::string> dependencies;  // target ids
    std::vector<Source> sources;
    std::vector<CompileGroup> compileGroups;
    std::vector<LinkFragment> link, archive;
    bool hasPrecompileHeaders = false;
    std::vector<std::string> cxxPrecompileHeaders;  // target_precompile_headers of C++ sources: "/abs/pch.h", "<vector>"
    std::vector<std::string> commands;  // every command of the backtrace graph
};

struct Configuration {
    std::string name;  // "Debug", "Release", ... ("" for a single-config tree without a build type)
    std::vector<Target> targets;
};

// One input file of the configure step (cmakeFiles-v1).
struct CmakeFile {
    std::string path;  // relative to the top source folder when inside it
    bool isCMake = false, isExternal = false, isGenerated = false;
};

struct Codemodel {
    std::filesystem::path sourceDir, buildDir;
    std::string projectName;  // the top-level project()
    std::vector<Configuration> configurations;
    std::map<std::string, std::string> cache;  // cache-v2 entries, when the reply has them
    std::vector<CmakeFile> cmakeFiles;         // cmakeFiles-v1 inputs, when the reply has them
};

// Writes the stateless queries for codemodel-v2, cache-v2 and cmakeFiles-v1
// into a build tree.
[[nodiscard]] diag::Result<void> writeQuery(const std::filesystem::path& build);

// True when the build tree has a File API reply index.
[[nodiscard]] bool hasReply(const std::filesystem::path& build);

// Reads the newest reply of a build tree (E3112 when there is none or it has
// no codemodel).
[[nodiscard]] diag::Result<Codemodel> read(const std::filesystem::path& build);

}  // namespace windhover::pkg::fileapi
