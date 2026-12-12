// Why an output would be rebuilt, from Ninja's own view of the build
// (`cmakeplus explain`, `cmakeplus build --explain`; Doc 4 §4.C, Doc 11 §11.6).
#pragma once

#include <cmakeplus/exec/ninja.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::exec {

// One `ninja explain:` line, rewritten for people.
struct ExplainReason {
    std::string path;     // the output the reason is about (relative to the root)
    std::string because;  // e.g. "is older than src/core.h"
};

struct DryRun {
    std::vector<ExplainReason> reasons;  // in Ninja's order, "X is dirty" lines dropped
    std::vector<std::string> dirty;      // outputs Ninja marked dirty
    std::vector<std::string> steps;      // descriptions of the actions that would run
};

// Rewrites one `ninja -d explain` message (without the "ninja explain: "
// prefix). Returns false for messages that carry no reason ("X is dirty").
[[nodiscard]] bool rewriteExplainLine(std::string_view line, ExplainReason& out);

// Parses the output of `ninja -n -d explain`. Pure (unit-tested).
[[nodiscard]] DryRun parseDryRun(std::string_view output);

// Runs `ninja -n -d explain <outputs>` (nothing is built).
[[nodiscard]] Result<DryRun> dryRun(const graph::Graph& g, const Tools& tools, const std::vector<std::string>& outputs);

// Header dependencies recorded in .ninja_deps by the last build.
struct RecordedDeps {
    std::string output;               // relative to the root
    bool valid = true;                // false: Ninja marked the record STALE
    std::vector<std::string> inputs;  // as Ninja stored them
};

// Parses the output of `ninja -t deps`. Pure (unit-tested).
[[nodiscard]] std::vector<RecordedDeps> parseDeps(std::string_view output);

// Runs `ninja -t deps <outputs>` (all outputs when empty).
[[nodiscard]] Result<std::vector<RecordedDeps>> recordedDeps(const graph::Graph& g, const Tools& tools,
                                                             const std::vector<std::string>& outputs);

}  // namespace cmakeplus::exec
