// The input pre-pass that keeps Ninja builds correct when a file changes
// without its mtime moving past its outputs' (Doc 6 §6.4): a file replaced
// by an older copy, `cp -p`, archive extraction, some VCS operations.
//
// After a successful build, the signature (size, mtime, change time, file id)
// of every input is recorded, including the header dependencies Ninja
// discovered. Before the next build, any input whose signature differs gets
// the outputs of the actions that read it deleted, so Ninja rebuilds them.
#pragma once

#include <cstdint>
#include <windhover/diag/error.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/graph/graph.hpp>

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::exec {

using diag::Result;

// Ninja's .ninja_deps (format version 4): output path -> discovered inputs,
// both as Ninja wrote them (relative to the build's working directory, or
// absolute). Returns an empty map for a missing or unreadable log.
[[nodiscard]] std::map<std::string, std::vector<std::string>> readNinjaDeps(const std::string& file);
[[nodiscard]] std::map<std::string, std::vector<std::string>> parseNinjaDeps(std::string_view bytes);

// The same log as it is stored: node paths, and per output node the nodes it
// read. `complete` is false when the file ends in a damaged or cut record.
struct NinjaDepsLog {
    std::vector<std::string> nodes;
    std::map<std::uint32_t, std::vector<std::uint32_t>> deps;
    bool complete = false;
};
[[nodiscard]] NinjaDepsLog parseNinjaDepsLog(std::string_view bytes);

// An mtime in Ninja's own units: Unix-epoch ns on POSIX; on Windows its
// FILETIME count (100 ns) shifted by 400 years (disk_interface.cc
// TimeStampFromFileTime).
[[nodiscard]] std::int64_t ninjaTimestamp(std::int64_t mtimeNs);

struct PrepassStats {
    std::size_t inputs = 0;       // signatures compared
    std::size_t changed = 0;      // inputs whose signature changed
    std::vector<std::string> changedFiles;  // the files among them
    std::size_t invalidated = 0;  // outputs deleted
    bool haveSignatures = false;  // a previous build recorded signatures to compare with
    std::size_t cutoff = 0;       // inputs whose edit only touched comments (Doc 19 P3)
    std::size_t kept = 0;         // compiles that an edited header does not change (adr-011)
    // Precompiled headers that compiles of this build use, when that is certain;
    // others with an edited input can wait.
    std::optional<std::set<std::string>> usedPchs;
    std::optional<std::string> headerErrors;  // what the compiler says about an edited header; nothing was changed
};

// E2101 (Doc 5 §5.4): a compile read a file in the build folder that no step
// it is ordered after produces. Either nothing declares it (a generator wrote
// it as a side effect) or its producer may still be running (a race).
struct UndeclaredInput {
    std::string output;    // the compile's output (absolute)
    std::string input;     // the file in the build folder (absolute)
    bool declared = false; // some step produces it, but not one this compile waits for
};
// Checks the dependency log of the last build; `only`, when given: what these
// actions read.
[[nodiscard]] std::vector<UndeclaredInput> undeclaredGeneratedInputs(const graph::Graph& g,
                                                                     const std::vector<graph::ActionId>* only = nullptr);

// The recorded signatures of a build folder next to the files as they are now.
// Needs no graph, so it can run while the graph loads.
struct InputScan;
[[nodiscard]] std::shared_ptr<const InputScan> scanInputs(const std::string& buildDir);

// Before running Ninja. `onChange` is called when a changed input means
// that something has to run, before anything is deleted or written. `scan`:
// a scan made just before; without one it is made here. `keep`: keep
// compiles that a header edit does not change, in a build of `outputs`.
[[nodiscard]] Result<PrepassStats> invalidateChangedInputs(const graph::Graph& g, const std::function<void()>& onChange = {},
                                                           std::shared_ptr<const InputScan> scan = {},
                                                           bool keep = false,
                                                           const std::vector<std::string>& outputs = {});

// Before Ninja runs: makes the precompiled headers again of which the pre-pass
// found a change that its users do not see, and those in `also` (see RestoreStats),
// without Ninja noticing. `only`, when given: just these of the former (by their
// first output). False: there were none.
bool refreshStalePchs(const graph::Graph& g, const Tools& tools, const std::set<std::string>* only = nullptr,
                      const std::set<std::string>& also = {});
// The same after a build of `outputs`, in a process of its own that the next
// build stops, so that the next compile does not wait for them.
void refreshStalePchsLater(const graph::Graph& g, const std::vector<std::string>& outputs);
[[nodiscard]] std::string backgroundLock(const std::string& buildDir);

// Skipping Ninja on a proven no-op (Doc 19 P4a). After a successful build of
// `outputs` (empty: everything), upToDateNote describes the graph, Ninja's files
// and the signature of every output. provenUpToDate then holds while the
// pre-pass found no changed input (`pre`), the graph and Ninja's files are the
// same, `outputs` were part of that build, and no output changed or vanished.
// forgetUpToDate drops the note before Ninja runs and returns it: with it and
// the actions that ran, upToDateNote only looks at the outputs of those.
[[nodiscard]] bool provenUpToDate(const graph::Graph& g, const PrepassStats& pre,
                                  const std::vector<std::string>& outputs);
std::string forgetUpToDate(const graph::Graph& g);
[[nodiscard]] std::string upToDateNote(const graph::Graph& g, const std::vector<std::string>& outputs, std::string_view previous = {},
                                       const std::vector<graph::ActionId>* ranActions = nullptr);
[[nodiscard]] Result<void> recordUpToDate(const graph::Graph& g, const std::string& note);
// Just before running Ninja: a file-system timestamp for "now" (the mtime of
// a marker file, so it has the file system's clock and granularity).
[[nodiscard]] std::int64_t buildStartStamp(const graph::Graph& g);
// After a successful build. An input outside the build folder whose mtime or
// change time is after `startStamp` changed while the build ran
// (Doc 6 §6.5.3): it is recorded as racy, so the next build reruns its
// consumers whatever the timestamps say. 0 disables the check.
// `ranActions`, when given, are the actions this build ran: inputs that only
// other actions read keep their recorded line without a stat. Returns whether
// the graph and every dependency list are the ones recorded before, so checks
// of them need to look at `ranActions` only.
[[nodiscard]] Result<bool> recordInputSignatures(const graph::Graph& g, std::int64_t startStamp = 0,
                                                 const std::vector<graph::ActionId>* ranActions = nullptr);

}  // namespace windhover::exec
