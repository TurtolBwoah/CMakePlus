// NinjaExecutor (Doc 4 §4.A.3, Doc 5 §5.13): emits out/<cfg>/build.ninja
// from the graph and runs the vendored ninja inside a Job Object.
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/graph/graph.hpp>
#include <windhover/platform/process.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::exec {

using diag::Result;

struct Tools {
    std::string ninja;  // absolute path to ninja(.exe)
    std::string self;   // absolute path to windhover(.exe), for internal wrappers
};

// Finds ninja: next to the windhover executable first (the shipped, pinned
// copy), then WINDHOVER_NINJA, then PATH.
[[nodiscard]] Result<std::string> findNinja();

// How many links of an LTO build run at once. Such a link uses every core for
// part of its time only, so two pay off on small machines too; Clang's full LTO
// uses little more than one core. Both only if the memory allows for them.
[[nodiscard]] std::uint64_t ltoLinksAtOnce(std::uint64_t cores, std::uint64_t memoryMiB, bool clangFull);

// Produces the text of build.ninja. Pure function (golden-tested).
[[nodiscard]] std::string emitNinja(const graph::Graph& g, const Tools& tools);

struct EmitResult {
    std::filesystem::path buildNinja;
    bool changed = false;
};

// Writes response files and build.ninja (only if its bytes differ, so
// Ninja's own regeneration logic stays quiet).
[[nodiscard]] Result<EmitResult> writeBuildFiles(const graph::Graph& g, const Tools& tools);

// True if every response file the graph needs exists (the no-op path skips
// writeBuildFiles, so it checks this instead).
[[nodiscard]] bool responseFilesPresent(const graph::Graph& g);

struct RunOptions {
    unsigned jobs = 0;          // 0: ninja's default
    bool keepGoing = false;
    bool verbose = false;
    bool explain = false;       // -d explain: ninja prints why each step runs
    bool unityRetry = false;    // failed unity chunks are for takeUnityFailures, not an error yet
    std::vector<std::string> outputs;  // explicit outputs to build; empty: default (all)
    std::string helpers;        // Helpers::address(), if other computers help
};

// After a runNinja with unityRetry: what to compile on its own because its unity
// chunk did not compile (the sources the errors name, or all of the chunk with
// `wholeChunks`), or because a link failed on the chunk.
struct UnityFailures {
    std::set<std::string> sources;  // absolute paths
    std::set<std::string> pchSources;  // what to compile without its project PCH
    bool fromLinks = false;
    bool links = false;  // some links failed, for whatever reason
    bool shared = false;  // one of them because a library is a shared one (link_mode = "auto")
    std::string otherErrors;  // of links that name no chunk: not shown yet
};
[[nodiscard]] UnityFailures takeUnityFailures(const graph::Graph& g, bool wholeChunks);
// The part of it that reads a compiler's output: indices into `members`.
[[nodiscard]] std::set<std::size_t> unityCulprits(std::string_view errors, const std::vector<std::string>& members);

// The environment ninja runs with: the captured toolchain environment (or
// the inherited one), plus the [cache] launcher's variables. nullopt: inherit.
[[nodiscard]] std::optional<platform::Environment> ninjaEnvironment(const graph::Graph& g);

// The sccache server keeps the storage settings it started with, so when the
// launcher's variables ([cache] remote) differ from the last build's (stamp in
// out/<cfg>/launcher-env.txt), stops the server; the first compile starts a
// new one with the new settings. No-op for other launchers.
void syncLauncherServer(const graph::Graph& g);

// Runs `ninja -f out/<cfg>/build.ninja` from the project root with the
// toolchain environment. Returns ninja's exit code. `early`: the Ninja that
// startNinjaEarly started with the same options.
[[nodiscard]] Result<int> runNinja(const graph::Graph& g, const Tools& tools, const RunOptions& opts,
                                   platform::GatedChild* early = nullptr);

// Starts that Ninja while the inputs are still being checked: it loads
// build.ninja and its logs, and looks at no other file before runNinja lets it
// go on. Dropping the child stops it. nullopt where that is not possible.
[[nodiscard]] std::optional<platform::GatedChild> startNinjaEarly(const graph::Graph& g, const Tools& tools,
                                                                  const RunOptions& opts);

// Runs a ninja tool (`-t <tool> args...`), e.g. cleandead or clean.
[[nodiscard]] Result<int> runNinjaTool(const graph::Graph& g, const Tools& tools, std::string_view tool,
                                       const std::vector<std::string>& args = {});

// One action run through Windhover's own cache: `wind __cache` (Doc 7 §7.12).
struct CachedRun {
    fp::Hash256 identity;  // graph::Action::identity
    bool direct = false;   // two-level key: K1 over inputs, K2 over discovered headers
    std::vector<std::string> inputs;    // declared inputs (hashed into K1)
    std::vector<std::string> made;      // identities of steps that say all about their output, once its inputs are known
    std::vector<std::string> outputs;   // stored and restored (the depfile included)
    std::vector<std::string> preserve;  // keep their mtime when the new content is equivalent
    std::string depfile;
    enum class Deps : std::uint8_t { None, Gcc, Msvc } deps = Deps::None;
    std::string depsPrefix;  // /showIncludes prefix
    std::string log;         // out/<cfg>/cache.log: one line per action (H hit, R remote hit, S stored,
                             // N compiled on another computer (helpers.hpp), I stored, half compiled (ir.cpp), U stored and uploaded, M not cacheable, F failed, V verification mismatch,
                             // Q not cached: quarantined rule class)
    std::string remote;      // [cache] remote: http(s) base URL, or empty
    bool remoteWritable = false;
    bool portable = false;   // [cache] portable: dependency paths and depfiles use $SRC for the root
    // A precompiled header or module: its file is never shared with other
    // folders or the remote (it names files by absolute path). Steps that use it are keyed by
    // what it was built from (`<pch>.key`), not by its bytes.
    bool pch = false;
    bool dwoLink = false;    // the object holds its split debug information: .dwo outputs are the same file
};
// Looks the action up; on a hit restores its outputs and replays its output,
// otherwise runs it and stores the result. Returns the exit code.
[[nodiscard]] Result<int> runCached(const CachedRun& run, const std::vector<std::string>& argv);
// Parses `__cache` options up to `--` into `run`; returns the command after it.
[[nodiscard]] Result<std::vector<std::string>> parseCacheArgs(const std::vector<std::string>& args, CachedRun& run);
// The argv of an action as build.ninja runs it, wrappers included. `wrapperArgs`
// gets the number of leading arguments that only matter when an output exists.
[[nodiscard]] std::vector<std::string> commandArgv(const graph::Graph& g, const graph::Action& a, const Tools& tools,
                                                   std::size_t* wrapperArgs = nullptr);

// Doc 19 P5: resolves the build against the cache before Ninja runs. Every
// out-of-date cached step that `outputs` need (empty: all) is looked up, in
// parallel and in dependency order, locally and then on the remote; hits are
// restored and recorded in Ninja's logs, so Ninja only sees the steps that are
// left. A step this phase leaves out for any reason just runs under Ninja,
// through the `__cache` wrapper.
struct RestoreOptions {
    std::vector<std::string> outputs;  // as RunOptions::outputs
    std::int64_t startStamp = 0;       // buildStartStamp() of this build
    bool commandsChanged = false;      // compare command lines too (after re-planning)
    unsigned jobs = 0;                 // commands at a time (precompiled headers, checks); 0: as many as cores
    // `wind fetch`: only bring remote results into the local cache.
    bool fetchOnly = false;
};
struct RestoreStats {
    std::size_t candidates = 0;  // out-of-date cached steps that were looked up
    std::size_t local = 0;       // hits in the local cache
    std::size_t fetched = 0;     // hits downloaded from the remote
    std::uint64_t bytes = 0;     // downloaded
    bool remoteFailed = false;
    bool wroteLogs = false;      // Ninja's logs grew
    // Placeholders (see below) that now hold their header, and headers that
    // compiles need but the cache does not have: for refreshStalePchs.
    bool filledPchs = false;
    std::set<std::string> pchsToMake{};
    std::size_t compilesLeft = 0;  // for Ninja, as far as this phase knows
};
[[nodiscard]] RestoreStats restoreFromCache(const graph::Graph& g, const Tools& tools, const RestoreOptions& o);
// restoreFromCache leaves a placeholder where a cached precompiled header would
// go, until a compile reads it. This fills in all of them, for a build that
// skips that phase. Returns the headers the cache no longer has.
[[nodiscard]] std::set<std::string> fillPlaceholders(const graph::Graph& g);

// Ninja's hash of a command line, as .ninja_log records it (format 6).
[[nodiscard]] std::uint64_t ninjaCommandHash(std::string_view command);
// An action's command line as Ninja sees it (after build.ninja's escapes).
[[nodiscard]] std::string ninjaCommand(const graph::Graph& g, const graph::Action& a, const Tools& tools);
// True for the vendored Ninja next to windhover: its logs' formats are known.
[[nodiscard]] bool isVendoredNinja(const Tools& tools);
// The environment and address-space settings Ninja (so every step) runs with.
[[nodiscard]] platform::ProcessSpec stepEnvironment(const graph::Graph& g);
// Reads `<k> <path>` lines (in/made/out/preserve) of a cache spec file into `run`.
[[nodiscard]] Result<void> readCacheSpec(std::string_view text, CachedRun& run);
// The spec file of a Declared action (its inputs and outputs), or "" for others.
[[nodiscard]] std::string cacheSpecPath(const graph::Graph& g, const graph::Action& a);

// Counts of out/<cfg>/cache.log, read (and emptied) after a build.
struct CacheLogCounts {
    std::size_t elsewhere = 0;     // came from another computer that helps with this build
    std::size_t hits = 0, remoteHits = 0, stored = 0, uploaded = 0, misses = 0, failed = 0, mismatches = 0;
    std::size_t remoteErrors = 0;  // actions whose remote lookup or upload failed
    std::size_t quarantined = 0;   // not cached: their rule class failed verification
    std::size_t sameCode = 0;      // of `stored`: only the first half was compiled, the code means the same (ir.cpp)
    // One line per cached action of the build: "<code> <first output>", the
    // codes as in cache.log (H hit, R remote hit, S stored, U uploaded, ...).
    std::string lines;
};
[[nodiscard]] CacheLogCounts takeCacheLog(const graph::Graph& g);

namespace detail {
// After a remote failure, later actions skip the remote for a minute instead
// of each waiting for its timeout. `root`: the cache folder.
[[nodiscard]] bool remoteRecentlyDown(const std::filesystem::path& root);
}  // namespace detail

// True if two import libraries (COFF archives) are equal after zeroing the
// timestamps link.exe writes into member headers, import objects and COFF
// headers (Doc 5 §5.11 early cutoff on import libraries).
[[nodiscard]] bool importLibsEquivalent(std::string_view a, std::string_view b);
// Byte-equal, or equal after zeroing COFF timestamps (archives and objects):
// what `__preserve-mtime` treats as unchanged.
[[nodiscard]] bool outputsEquivalent(std::string_view a, std::string_view b);
// True if both are COFF objects with the same time stamp, other than 0 (none).
[[nodiscard]] bool sameCoffTimestamp(std::string_view a, std::string_view b);

// Internal wrapper behind `wind __preserve-mtime <file>... -- <cmd...>`:
// runs the command and, for each listed file whose new content is equivalent
// to the old one, restores the old mtime so Ninja's restat prunes consumers.
// The `__generate` wrapper: runs a generator, then moves each staged output
// over its final path unless the content is unchanged (or `always`).
[[nodiscard]] Result<int> runGenerator(const std::vector<std::pair<std::string, std::string>>& outputs,
                                       bool always, const std::vector<std::string>& argv);

// Sleeps until the clock's second differs from every file's mtime. MSVC's
// incremental linker finds changed library members by their object's time in
// whole seconds: an object recompiled within the same second would leave the
// program out of date.
void waitForNewSecond(const std::vector<std::string>& files);

[[nodiscard]] Result<int> runPreservingMtime(const std::vector<std::string>& files,
                                             const std::vector<std::string>& argv);

// Escapes a path for a Ninja build line ('$', ' ', ':').
[[nodiscard]] std::string ninjaEscapePath(std::string_view s);
// Escapes a variable value ('$').
[[nodiscard]] std::string ninjaEscapeValue(std::string_view s);

}  // namespace windhover::exec
