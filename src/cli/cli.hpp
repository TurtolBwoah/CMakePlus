// Private to the cli module.
#pragma once

#include <windhover/diag/codes.hpp>
#include <windhover/diag/error.hpp>
#include <windhover/diag/render.hpp>
#include <windhover/exec/prepass.hpp>
#include <windhover/graph/graph.hpp>
#include <windhover/manifest/manifest.hpp>
#include <windhover/pkg/probe.hpp>
#include <windhover/platform/process.hpp>
#include <windhover/profile/profile.hpp>
#include <windhover/toolchain/toolchain.hpp>

#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace windhover::cli {

enum ExitCode : int { kOk = 0, kBuildFailed = 1, kUsage = 2, kInternal = 3, kTestsFailed = 4 };

struct GlobalOptions {
    std::filesystem::path directory;  // -C
    bool color = false;
    bool refreshToolchain = false;
    std::map<std::string, std::string> options;  // -D name=value; an empty value goes back to the default
    std::optional<std::string> platform;  // --platform
};

struct BuildOptions {
    std::optional<std::string> config;
    unsigned jobs = 0;
    bool keepGoing = false;
    bool verbose = false;
    bool explain = false;  // ninja -d explain
    // --shard <i>/<n>: only the i-th part of the compiles, for the cache.
    unsigned shard = 0, shards = 0;
    // --flamegraph[=<file>]: write a flame graph of step times after the
    // build for Flamegrapher (an empty string means out/<config>/build.flamegraph;
    // a .svg/.html/.png/.json name is converted with `flamegrapher convert`).
    std::optional<std::string> flamegraph;
    // --install-flamegrapher: install Flamegrapher without asking when
    // --flamegraph needs it and it is missing.
    bool installFlamegrapher = false;
    // --with <host>: other computers that compile for this build, over SSH.
    std::vector<std::string> with;
    std::vector<std::string> targets;
};

struct TestOptions {
    BuildOptions build;  // build.targets: test names to run (empty = all)
    std::vector<std::string> labels;
    std::vector<std::string> excludeLabels;
    std::vector<std::string> extraArgs;  // after "--": passed to every test
    std::optional<std::filesystem::path> junit;
    bool noBuild = false;
    bool rerun = false;  // also the tests whose last pass still stands
    bool list = false;
};

// Shared state of one invocation: the loaded manifest and how to report.
struct Session {
    GlobalOptions global;
    std::filesystem::path root;
    std::string memberDir;     // workspace member we were started in, relative to root ("" = root)
    std::string manifestText;  // every manifest read, framed, and what scripts made (part of the no-op key)
    std::optional<manifest::Manifest> manifest;
    diag::SourceMap sources;
    // build --time-trace / --time-trace=off: Clang -ftime-trace for every
    // compile. Sticky per config (.windhover/<config>/time-trace); unset keeps
    // what the last build used.
    std::optional<bool> timeTrace;
    bool recordProfile = false;  // `pgo`: this run builds programs that record what runs
    std::string platform;  // the system to build for (toolchain::platformName); empty: this machine
    bool packagesInstalled = false;  // by this run: files that steps read are new

    void report(const diag::Error& e) const;
    void report(const diag::Diagnostics& d) const;
};

// The code of the first error reported in this run that has an entry in the
// error index ("" if none); main() ends with a pointer to `wind explain`.
std::string& firstIndexedCode();

// Finds the project root (the nearest directory with windhover.toml, starting
// at -C or the current directory) and loads the manifest. Reports problems.
[[nodiscard]] bool loadProject(Session& s);
// Only locates the project root (for commands that work with a broken manifest).
[[nodiscard]] bool findRoot(Session& s);

struct Prepared {
    std::unique_ptr<toolchain::Toolchain> toolchain;
    std::optional<graph::Graph> graph;
    bool regenerated = false;
    std::future<std::shared_ptr<const exec::InputScan>> inputs;  // started by cmdBuild
};

// Resolve + plan, or reuse graph.bin when nothing changed (the no-op fast path).
[[nodiscard]] std::optional<Prepared> prepare(Session& s, const std::string& config, bool replan = false);  // replan: even if no input of the plan changed

// Targets that `build`/`test` act on when none are named: the targets of
// the workspace member we were started in, else of [workspace]
// default_members; empty means all.
[[nodiscard]] std::vector<std::string> defaultTargets(const Session& s);

// Runs ninja for `outputs` (empty: everything) of a prepared graph.
int buildOutputs(Session& s, Prepared& p, const std::string& config, const BuildOptions& o,
                 std::vector<std::string> outputs);

// Installs [dependencies] with vcpkg (when their inputs changed) and resolves
// every package reference. An empty set when there are no dependencies;
// nullopt after reporting an error.
[[nodiscard]] std::optional<pkg::PackageSet> resolveDependencies(Session& s, const toolchain::Toolchain& tc,
                                                                 bool force);

// `wind tune`: tries speed settings on the project and keeps what wins.
int cmdTune(Session& s, const BuildOptions& o, bool apply);
// One of its builds, with "std_pch=true" and the like in place of the manifest's settings.
int buildForTuning(Session& s, const std::string& config, unsigned jobs, const std::vector<std::string>& settings);
// `text` of a manifest with `line` as the `key` of [table]. Pure.
[[nodiscard]] std::string setInTable(std::string_view text, const std::string& table, const std::string& key, const std::string& line);

// What to look for a toolchain with, for `platform` (empty: this machine).
[[nodiscard]] toolchain::DiscoveryRequest discoveryRequest(const Session& s, std::string_view platform);
// Building for another platform: first the host_tool programs its steps run, for this machine.
[[nodiscard]] int buildHostTools(Session& s, const std::string& config, const BuildOptions& o);
int cmdBuild(Session& s, const BuildOptions& o);
// The list that `templates --share` writes, next to the manifest.
[[nodiscard]] std::filesystem::path sharedFunctionsFile(const Session& s, std::string config);
// The profile that `pgo` writes, next to the manifest; optimized builds of the config use it.
[[nodiscard]] std::filesystem::path profileFile(const Session& s, std::string config);
int cmdPgo(Session& s, const BuildOptions& o, const std::vector<std::string>& command);
// Functions of it that this checkout could not share after an edit.
[[nodiscard]] std::filesystem::path keptFunctionsFile(const Session& s, const std::string& config);
// Clang -ftime-trace files of the graph's compiles (empty unless built with --time-trace).
std::map<std::uint32_t, profile::CompileTrace> loadTimeTraces(const graph::Graph& g);
// Writes the .flamegraph file when `requested` (see BuildOptions::flamegraph).
void writeFlameGraph(const graph::Graph& g, const std::optional<std::string>& requested);
// Flamegrapher (the viewer for --flamegraph): its executable on PATH or in
// its installers' default folders.
std::optional<std::filesystem::path> findFlamegrapher();
// Before a --flamegraph build: when Flamegrapher is missing, asks to install
// it (installs without asking with `install`, or FLAMEGRAPHER_AUTO_INSTALL=1).
// Returns kOk to go on, kUsage when it is declined or cannot be installed.
int ensureFlamegrapher(bool install);
// Windhover Clang: `wind toolchain install` (reinstalls with `force`).
int installTunedClang(bool force);
// Before toolchain discovery: when Windhover Clang comes first but is missing,
// offers to install it (asking again before going without it). Never fails;
// discovery then falls back to the next toolchain.
void offerTunedClang(const std::vector<std::string>& prefer);
// `wind add <library>... [--to <target>]`.
int cmdAdd(Session& s, const std::vector<std::string>& libraries, const std::string& to);
int cmdDeps(Session& s, const std::string& action);
int cmdFetch(Session& s, std::optional<std::string> config);
int cmdWatch(Session& s, const BuildOptions& o);
// Builds origin's main branch (or o.targets[0]) in a checkout of its own, for the cache.
int cmdWarm(Session& s, const BuildOptions& o);
// Compiles the text on stdin as the content of `file`, for a later build to use.
int cmdAhead(Session& s, const std::optional<std::string>& config, const std::string& file);
int cmdTest(Session& s, const TestOptions& o);
// `wind new [<folder>]`: a windhover.toml for the sources there, or with a first program.
int cmdNew(Session& s, const std::vector<std::string>& args);
// `wind run [<target>] [-- <args>]`: builds a program and starts it; returns its exit code.
int cmdRun(Session& s, BuildOptions o, const std::vector<std::string>& args);
// What starts programs of the toolchain's platform here: empty for this machine's own;
// nullopt after reporting that nothing does.
[[nodiscard]] std::optional<std::vector<std::string>> programRunner(const Session& s, const toolchain::Platform& platform);
int cmdClean(Session& s, std::optional<std::string> config, bool all);
int cmdDoctor(Session& s);
// What the windhover.build scripts made, as TOML.
int cmdShow(Session& s);
// The options of the windhover.build scripts.
int cmdOptions(Session& s);
// The -D options of this run on top of the ones that earlier runs saved in .windhover/options.
[[nodiscard]] manifest::ScriptInputs scriptInputs(const Session& s);  // for s.platform
int cmdExplain(Session& s, std::optional<std::string> config, const std::vector<std::string>& args);
// PCH candidates per target (report --pch, pch --apply).
[[nodiscard]] std::vector<profile::PchSuggestion> pchSuggestions(const graph::Graph& g, const std::vector<profile::Step>& latest);
int cmdReport(Session& s, std::optional<std::string> config, std::size_t top, bool pch,
              const std::optional<std::string>& flamegraph = std::nullopt);
// What the edits since `commit` do to compile times; fails when they add more than `maxSlower` seconds.
int cmdReportAgainst(Session& s, const BuildOptions& o, const std::string& commit, std::optional<double> maxSlower);
// Runs fn(0..n-1) on all cores.
void parallel(std::size_t n, const std::function<void(std::size_t)>& fn);
// `like`'s compile command writing to `output` (and `output`.d), for the
// source `source` when given, without tracing or listing headers, with extra Clang flags.
[[nodiscard]] platform::ProcessSpec compileLike(const graph::Graph& g, const graph::Action& like, const std::string& output,
                                                const std::string& source, const std::vector<std::string>& extra);
int cmdCheckUnity(Session& s, std::optional<std::string> config, unsigned jobs);
int cmdCheckStdPch(Session& s, std::optional<std::string> config);
int cmdExplainCache(Session& s, std::optional<std::string> config);
int cmdPch(Session& s, std::optional<std::string> config, const std::vector<std::string>& args, bool apply);
// The literal folder in front of a sources pattern: "core/src/**/*.cpp" -> "core/src".
[[nodiscard]] std::string literalDir(std::string_view pattern);
// Without surrounding spaces, tabs and '\r'.
[[nodiscard]] std::string trim(std::string_view s);
// Repeated template instantiations per target, or (apply) one target's moved
// into one source file, if that is measurably faster and still builds.
int cmdTemplates(Session& s, const BuildOptions& o, std::size_t top, bool apply);
int cmdShareFunctions(Session& s, const BuildOptions& o);
int cmdGraph(Session& s, std::optional<std::string> config, bool dot);
int cmdIde(Session& s, const std::vector<std::string>& args);
int cmdCache(Session& s, const std::vector<std::string>& args);
// `custom`: the CMake options after --custom.
int cmdImport(Session& s, std::vector<std::string> args, const std::optional<std::string>& output, bool force,
              const std::optional<std::vector<std::string>>& custom);

}  // namespace windhover::cli
