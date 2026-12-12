// Build profiler (Doc 4 §4.B.6, Doc 12 M3): per-action timings from Ninja's
// .ninja_log, Chrome trace export, critical path, and the `cmakeplus report`
// summary. Everything here is pure (no process or file access) so it is unit-
// and fuzz-tested; the cli reads and writes the files.
#pragma once

#include <cmakeplus/graph/graph.hpp>

#include <cstdint>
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
    [[nodiscard]] std::uint64_t durationMs() const noexcept { return endMs - startMs; }
};

// Maps log records to the graph's actions (one step per action, even when
// the action has several outputs), sorted by start time, with lanes assigned.
// Records of outputs the graph does not know are dropped.
[[nodiscard]] std::vector<Step> stepsOf(const graph::Graph& g, const std::vector<LogEntry>& entries);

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

// "1.23 s" / "456 ms".
[[nodiscard]] std::string formatDuration(std::uint64_t ms);

}  // namespace cmakeplus::profile
