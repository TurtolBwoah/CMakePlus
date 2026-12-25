// Build profiler (Doc 4 §4.B.6, Doc 12 M3): per-action timings from Ninja's
// .ninja_log, Chrome trace export, critical path, and the `cmakeplus report`
// summary. Everything here is pure (no process or file access) so it is unit-
// and fuzz-tested; the cli reads and writes the files.
#pragma once

#include <cmakeplus/graph/graph.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::profile {

// One .ninja_log record (format v5 or v6): times are milliseconds since the
// ninja process started; one record per output.
struct LogEntry {
    std::uint64_t startMs = 0;
    std::uint64_t endMs = 0;
    std::string output;  // as written in build.ninja (relative to the root)
};

// Parses .ninja_log text. Unknown versions and malformed lines are skipped.
[[nodiscard]] std::vector<LogEntry> parseNinjaLog(std::string_view text);

// The records of the most recent ninja run: those after `offset` bytes when
// the log only grew since then, else the trailing records whose end times
// do not decrease (Ninja appends a record when each command finishes).
[[nodiscard]] std::vector<LogEntry> lastRun(std::string_view text, std::uint64_t offset = 0);

// The newest record per output, over the whole log.
[[nodiscard]] std::vector<LogEntry> latestPerOutput(const std::vector<LogEntry>& entries);

struct Step {
    graph::ActionId action;
    std::uint64_t startMs = 0;
    std::uint64_t endMs = 0;
    std::uint32_t lane = 0;  // trace row: steps on one lane never overlap
    char cache = 0;          // CMake+'s own cache: 'H' hit, 'R' remote hit, 'S'/'U' stored, 0 unknown
    [[nodiscard]] std::uint64_t durationMs() const noexcept { return endMs - startMs; }
};

// Maps log records to the graph's actions (one step per action, even when
// the action has several outputs), sorted by start time, with lanes assigned.
// Records of outputs the graph does not know are dropped.
[[nodiscard]] std::vector<Step> stepsOf(const graph::Graph& g, const std::vector<LogEntry>& entries);

// Applies a build's cache status lines ("<code> <first output>", as
// exec::CacheLogCounts::lines and out/<config>/cache-status.txt hold them)
// to its steps. Pure.
void applyCacheStatus(const graph::Graph& g, std::vector<Step>& steps, std::string_view lines);
// "restored from the cache" / "stored in the cache" / ..., or "" for 0.
[[nodiscard]] std::string_view cacheStatusText(char code);

// Chrome trace JSON (chrome://tracing, Perfetto, speedscope).
[[nodiscard]] std::string chromeTrace(const graph::Graph& g, const std::vector<Step>& steps);

struct CriticalPath {
    std::uint64_t totalMs = 0;               // length of the longest chain
    std::vector<graph::ActionId> chain;      // first to last
};

// The longest chain of dependent actions, weighting each action by its
// step's duration (0 for actions without a step).
[[nodiscard]] CriticalPath criticalPath(const graph::Graph& g, const std::vector<Step>& steps);

struct ReportOptions {
    std::size_t top = 10;
};

// The text of `cmakeplus report`: the last run, the slowest compiles and
// links, time per target, and the critical path of a full build estimated
// from the latest timing of every action.
[[nodiscard]] std::string report(const graph::Graph& g, const std::vector<Step>& lastRun,
                                 const std::vector<Step>& latest, const ReportOptions& o);

// ---- Clang -ftime-trace (`cmakeplus build --time-trace`, Doc 4 §4.B.6)

// One compile's trace: where its time went, by header.
struct CompileTrace {
    struct Include {
        std::string path;           // normalized ("/a/b/../c.h" -> "/a/c.h")
        std::uint64_t us = 0;       // inclusive: parsing it and what it includes
        std::int32_t parent = -1;   // index of the including header, -1 = the source itself
    };
    std::uint64_t totalUs = 0;     // ExecuteCompiler
    std::uint64_t frontendUs = 0;  // parsing and semantic analysis
    std::uint64_t backendUs = 0;   // optimization and code generation
    std::vector<Include> includes;  // in the order they were entered (parents first)
    // Outermost template instantiations (InstantiateClass/Function), each
    // with what it instantiated in turn (Doc 19 P9).
    struct Instantiation {
        std::string name;  // "std::vector<int>"
        std::uint64_t us = 0;
    };
    std::vector<Instantiation> instantiations;
    // Every InstantiateFunction event, nested ones too: `cmakeplus templates`
    // looks for the project's own templates inside others.
    struct FunctionInstantiation {
        std::string name;          // "game::Matrix<float>::invert"
        std::uint64_t us = 0;      // inclusive
        std::int32_t parent = -1;  // index of the instantiation it ran inside, -1 = none
    };
    std::vector<FunctionInstantiation> functions;
};

// Parses a Clang -ftime-trace JSON file. Includes shorter than Clang's
// granularity (500 us by default) are not in the file. nullopt when the
// text is not such a trace. Pure (fuzzed).
[[nodiscard]] std::optional<CompileTrace> parseTimeTrace(std::string_view json);

// Where a compile's -ftime-trace file is: its first output with the
// extension replaced by .json, if the action was compiled with -ftime-trace;
// "" otherwise.
[[nodiscard]] std::string timeTracePath(const graph::Graph& g, const graph::Action& a);

// A short name for a header: relative to `root` when under it, else the
// part after the last "/include/" ("c++/v1/vector"), else the path.
[[nodiscard]] std::string headerLabel(std::string_view path, std::string_view root);

struct HeaderCost {
    std::string path;
    std::uint64_t us = 0;      // summed over compiles (inclusive)
    std::size_t compiles = 0;  // compiles that included it
    // The include edge most of that time came through (Doc 19 P9): the
    // header that includes it most expensively, "" when that is the source
    // files themselves.
    std::string via;
    std::uint64_t viaUs = 0;
};

// The most expensive headers over all traced compiles, most expensive first.
[[nodiscard]] std::vector<HeaderCost> headerCosts(const std::map<std::uint32_t, CompileTrace>& traces);

// The "Most expensive headers" section of `cmakeplus report`.
[[nodiscard]] std::string headerReport(const std::vector<HeaderCost>& costs, std::size_t traced, std::uint64_t totalUs,
                                       std::string_view root, std::size_t top);

struct TemplateCost {
    std::string name;          // an instantiation, or a family ("std::vector") when grouped
    std::uint64_t us = 0;      // summed over compiles
    std::size_t compiles = 0;  // compiles that instantiated it
};
// The most expensive template instantiations over all traced compiles,
// each one, or grouped by family (the name before its first '<').
[[nodiscard]] std::vector<TemplateCost> templateCosts(const std::map<std::uint32_t, CompileTrace>& traces, bool families);
// The "Most expensive templates" section of `cmakeplus report`.
[[nodiscard]] std::string templateReport(const std::vector<TemplateCost>& families, const std::vector<TemplateCost>& each,
                                         std::uint64_t totalUs, std::size_t top);

// ---- Explicit instantiations (`cmakeplus templates`, Doc 19 P9)

// A template instantiation that `extern template` can keep out of the
// compiles that repeat it.
struct TemplateUse {
    std::string decl;  // what follows "template ": "class game::Matrix<float>", "int game::sum<int>(int)"
    std::map<std::uint32_t, std::uint64_t> us;  // compile (ActionId::v) -> time in its function bodies
};

// The candidates of all traced compiles, most expensive first. Only function
// bodies count: `extern template` never saves instantiating a class
// definition. Traces name function templates without their signature, so
// `symbols` gives each compile's demangled weak functions
// ("int game::sum<int>(int)", from nm). Left out: names no other file can
// spell (lambdas, unnamed namespaces), the standard library's internals, and
// what the C++ standard forbids to instantiate explicitly (std templates
// without a project type, std function templates). Pure.
[[nodiscard]] std::vector<TemplateUse> templateUses(const std::map<std::uint32_t, CompileTrace>& traces,
                                                    const std::map<std::uint32_t, std::vector<std::string>>& symbols);

// The `extern template` lines of a header, as "template <decl>" without
// spaces (compare with squeeze()).
[[nodiscard]] std::vector<std::string> externTemplates(std::string_view header);
// `text` without spaces.
[[nodiscard]] std::string squeeze(std::string_view text);

// `header` with `block` (whole lines) added after its last declaration: at
// the end with #pragma once, else before the include guard's #endif. When the
// line `marker` is there already, right below it (and without repeating it).
// nullopt when the header has neither. Pure.
[[nodiscard]] std::optional<std::string> addToHeader(std::string_view header, std::string_view marker,
                                                     std::string_view block);

// Which lines of the probe file (named `file`, first line 1) Clang's errors
// lead to. nullopt when the first error leads to none, or one leads to line 1
// (the include). the "file:line:" and "file(line" styles. Pure.
[[nodiscard]] std::optional<std::vector<std::size_t>> probeErrorLines(std::string_view output, std::string_view file);

// ---- Flame graph (`cmakeplus build --flamegraph`, `cmakeplus report --flamegraph`)

// One frame of the build flame graph.
struct FlameFrame {
    std::string name;
    std::string detail;    // steps: description, cache status and whether it ran; headers: full path
    std::string category;  // "" (steps and folders), "header" or "codegen"
    std::uint64_t us = 0;  // inclusive
    std::size_t steps = 0;
    std::vector<std::size_t> children;  // indices into the frame list, widest first
};

// Where build time goes, as a merged tree: frame 0 ("all steps") spans all
// step time; above it come targets, then the folders and file of each
// compiled source (other steps are one frame, "LINK app"). Widths are the
// latest duration of each step. With `traces` (keyed by ActionId::v), a
// traced compile's frame gets its includes above it (nested as they were
// included) and a "(codegen)" frame, scaled to the step's time. Pure.
[[nodiscard]] std::vector<FlameFrame> flameGraphTree(const graph::Graph& g, const std::vector<Step>& latest,
                                                     const std::vector<Step>& lastRun,
                                                     const std::map<std::uint32_t, CompileTrace>& traces = {});

// The tree as a .flamegraph file (zstd-compressed), for Flamegrapher
// (`flamegrapher <file>` opens it; `flamegrapher convert` makes svg/html/png).
// Title "Build flame graph: <project> (<config>)"; wall time from `lastRun`.
[[nodiscard]] std::string flameGraphFile(const graph::Graph& g, const std::vector<Step>& latest,
                                         const std::vector<Step>& lastRun,
                                         const std::map<std::uint32_t, CompileTrace>& traces = {});

// ---- PCH suggestions (Doc 18 L6 suggest mode, `cmakeplus report --pch`)

// The `#include <...>` lines of a C/C++ source, in order. Comments and
// `#include "..."` are skipped. Pure (fuzzed).
[[nodiscard]] std::vector<std::string> angleIncludes(std::string_view source);

struct PchCandidate {
    std::string header;     // as written: "vector", "fmt/core.h"
    std::size_t users = 0;  // C++ files of the target that include it directly
    std::uint64_t us = 0;   // with -ftime-trace: time spent parsing it, summed over the target's compiles
};

struct PchSuggestion {
    std::string target;
    std::size_t sources = 0;      // C++ files
    std::uint64_t compileMs = 0;  // latest compile time of those files
    bool hasPch = false;
    std::vector<PchCandidate> headers;  // most used first
};

// For each target with at least `minSources` C++ files: the angle-bracket
// headers that at least half of them include directly. `includes` maps a
// source's absolute path to angleIncludes() of its text. Targets are sorted
// by compile time, slowest first.
// `isProjectHeader(target, header)` is true for headers the project itself
// owns (found in a non-system include folder): they change often, so they
// are never suggested.
// With -ftime-trace `traces` (keyed by ActionId::v), headers are ranked by
// measured parse time instead of how many files include them.
[[nodiscard]] std::vector<PchSuggestion> suggestPch(
    const graph::Graph& g, const std::map<std::string, std::vector<std::string>>& includes,
    const std::vector<Step>& latest, const std::function<bool(std::uint32_t, const std::string&)>& isProjectHeader,
    std::size_t minSources = 3, const std::map<std::uint32_t, CompileTrace>& traces = {});

[[nodiscard]] std::string pchReport(const std::vector<PchSuggestion>& s, std::size_t top);

// "1.23 s" / "456 ms".
[[nodiscard]] std::string formatDuration(std::uint64_t ms);

}  // namespace cmakeplus::profile
