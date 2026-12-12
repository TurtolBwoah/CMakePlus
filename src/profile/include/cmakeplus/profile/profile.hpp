// Build profiler (Doc 4 §4.B.6, Doc 12 M3): per-action timings from Ninja's
// .ninja_log, Chrome trace export, critical path, and the `cmakeplus report`
// summary. Everything here is pure (no process or file access) so it is unit-
// and fuzz-tested; the cli reads and writes the files.
#pragma once

#include <cmakeplus/graph/graph.hpp>

#include <cstdint>
#include <functional>
#include <map>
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

// ---- Flame graph (`cmakeplus build --flamegraph`, `cmakeplus report --flamegraph`)

// A standalone, interactive SVG flame graph of where build time goes: the
// root spans all step time; above it come targets, then the folders and file
// of each compiled source (other steps are one frame, "LINK app"). Widths are
// the latest duration of each step. Hovering shows a frame's time and share,
// clicking zooms into it (an embedded script; without it the full graph still
// renders). Pure.
[[nodiscard]] std::string flameGraphSvg(const graph::Graph& g, const std::vector<Step>& latest,
                                        const std::vector<Step>& lastRun);

// ---- PCH suggestions (Doc 18 L6 suggest mode, `cmakeplus report --pch`)

// The `#include <...>` lines of a C/C++ source, in order. Comments and
// `#include "..."` are skipped. Pure (fuzzed).
[[nodiscard]] std::vector<std::string> angleIncludes(std::string_view source);

struct PchCandidate {
    std::string header;     // as written: "vector", "fmt/core.h"
    std::size_t users = 0;  // C++ files of the target that include it directly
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
[[nodiscard]] std::vector<PchSuggestion> suggestPch(
    const graph::Graph& g, const std::map<std::string, std::vector<std::string>>& includes,
    const std::vector<Step>& latest, const std::function<bool(std::uint32_t, const std::string&)>& isProjectHeader,
    std::size_t minSources = 3);

[[nodiscard]] std::string pchReport(const std::vector<PchSuggestion>& s, std::size_t top);

// "1.23 s" / "456 ms".
[[nodiscard]] std::string formatDuration(std::uint64_t ms);

}  // namespace cmakeplus::profile
