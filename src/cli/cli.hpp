// Private to the cli module.
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/diag/render.hpp>
#include <cmakeplus/graph/graph.hpp>
#include <cmakeplus/manifest/manifest.hpp>
#include <cmakeplus/toolchain/toolchain.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cmakeplus::cli {

enum ExitCode : int { kOk = 0, kBuildFailed = 1, kUsage = 2, kInternal = 3, kTestsFailed = 4 };

struct GlobalOptions {
    std::filesystem::path directory;  // -C
    bool color = false;
    bool refreshToolchain = false;
};

struct BuildOptions {
    std::optional<std::string> config;
    unsigned jobs = 0;
    bool keepGoing = false;
    bool verbose = false;
    std::vector<std::string> targets;
};

struct TestOptions {
    BuildOptions build;  // build.targets: test names to run (empty = all)
    std::vector<std::string> labels;
    std::vector<std::string> excludeLabels;
    std::vector<std::string> extraArgs;  // after "--": passed to every test
    std::optional<std::filesystem::path> junit;
    bool noBuild = false;
    bool list = false;
};

// Shared state of one invocation: the loaded manifest and how to report.
struct Session {
    GlobalOptions global;
    std::filesystem::path root;
    std::string manifestText;
    std::optional<manifest::Manifest> manifest;
    diag::SourceMap sources;

    void report(const diag::Error& e) const;
    void report(const diag::Diagnostics& d) const;
};

// Finds the project root (the nearest directory with cmakeplus.toml, starting
// at -C or the current directory) and loads the manifest. Reports problems.
[[nodiscard]] bool loadProject(Session& s);
// Only locates the project root (for commands that work with a broken manifest).
[[nodiscard]] bool findRoot(Session& s);

struct Prepared {
    std::unique_ptr<toolchain::Toolchain> toolchain;
    std::optional<graph::Graph> graph;
    bool regenerated = false;
};

// Resolve + plan, or reuse graph.bin when nothing changed (the no-op fast path).
[[nodiscard]] std::optional<Prepared> prepare(Session& s, const std::string& config);

// Runs ninja for `outputs` (empty: everything) of a prepared graph.
int buildOutputs(Session& s, Prepared& p, const std::string& config, const BuildOptions& o,
                 std::vector<std::string> outputs);

int cmdBuild(Session& s, const BuildOptions& o);
int cmdTest(Session& s, const TestOptions& o);
int cmdClean(Session& s, std::optional<std::string> config, bool all);
int cmdDoctor(Session& s);
int cmdGraph(Session& s, std::optional<std::string> config, bool dot);

}  // namespace cmakeplus::cli
