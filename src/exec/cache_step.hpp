// Private to exec: one step against CMake+'s own cache, shared by the
// `__cache` wrapper (cached.cpp) and the restore phase that runs inside
// cmakeplus before Ninja starts (restore.cpp).
#pragma once

#include <cmakeplus/cache/cache.hpp>
#include <cmakeplus/cache/remote.hpp>
#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/process.hpp>

#include <array>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cmakeplus::exec::detail {

// Content hashes and existence of files, each asked of the disk once. Safe to
// share between threads. A precompiled header with a valid key file (see
// writePchKeys) hashes to that key: what it was built from, not its bytes,
// which differ from build to build and from folder to folder. MSVC's hashes to
// its bytes (see pchKeyedByContent).
// In portable mode (`root` given) the project root in cmakeplus's own wrapper
// files (precompiled headers, unity chunks: lists of includes) counts as $SRC.
class FileFacts {
public:
    explicit FileFacts(std::string root = {}) : root_(std::move(root)) {}
    [[nodiscard]] std::optional<fp::Hash256> hash(const std::string& path);
    [[nodiscard]] bool exists(const std::string& path);
    // The file was just read, or written, with this content.
    void setContent(const std::string& path, std::string_view content);
    void set(const std::string& path, const fp::Hash256& h);

private:
    struct Shard {
        std::mutex mutex;
        std::unordered_map<std::string, std::optional<fp::Hash256>> hashes;
        std::unordered_map<std::string, bool> exists;
    };
    Shard& shardOf(const std::string& path) { return shards_[std::hash<std::string>{}(path) % shards_.size()]; }
    [[nodiscard]] fp::Hash256 hashOf(const std::string& path, std::string_view content) const;
    std::string root_;
    std::array<Shard, 32> shards_;
};

// Portable mode (Doc 7 §7.6): recorded dependency paths and depfile contents
// name the project root as $SRC; `root` is empty otherwise.
struct RootMap {
    std::string root;
    [[nodiscard]] std::string toPortable(std::string_view s) const { return fp::mapRoot(s, root, "$SRC"); }
    [[nodiscard]] std::string toLocal(std::string_view s) const {
        return root.empty() ? std::string(s) : fp::mapRoot(s, "$SRC", root);
    }
};
// For the current folder, which is the project root for every step.
[[nodiscard]] RootMap rootMapFor(bool portable);

struct Hit {
    fp::Hash256 key;  // K1 (declared inputs) or K2 (compiles)
    cache::ActionResult result;
    std::vector<std::string> contents;  // of result.outputs, verified
    std::string stdoutText;
    bool remote = false;
    std::uint64_t downloaded = 0;  // bytes
};

[[nodiscard]] fp::Hash256 firstKey(const CachedRun& r, FileFacts& files);
[[nodiscard]] std::vector<std::string> searchDirsFor(const CachedRun& run, const std::vector<std::string>& argv);
[[nodiscard]] std::optional<Hit> lookupLocal(cache::Store& store, const fp::Hash256& k1, const CachedRun& run,
                                             const std::vector<std::string>& searchDirs, const RootMap& map, FileFacts& files);
[[nodiscard]] std::optional<Hit> lookupRemote(cache::Remote& remote, cache::Store& store, const fp::Hash256& k1,
                                              const CachedRun& run, const std::vector<std::string>& searchDirs,
                                              const RootMap& map, FileFacts& files);

// Writes a hit's outputs; the depfile only `withDepfile`.
[[nodiscard]] Result<void> restore(const Hit& hit, const CachedRun& run, const RootMap& map, bool withDepfile);

// How a step's own command runs: the wrapper inherits everything from Ninja;
// inside cmakeplus the environment must be given.
struct CommandContext {
    std::optional<platform::Environment> env;
    bool stableAddresses = false;
};
// Runs the command; files in run.preserve keep their mtime when unchanged.
[[nodiscard]] Result<platform::ProcessResult> runCommand(const CachedRun& run, const std::vector<std::string>& argv,
                                                         const CommandContext& ctx);

// The sampling verifier (Doc 7 §7.5): whether this hit is one to check, and
// the check: runs the command, compares, and leaves the cached bytes in
// place. A difference is reported and quarantines the step's rule class.
[[nodiscard]] bool shouldVerify(const CachedRun& run, bool remoteHit);
enum class Verified : std::uint8_t { Same, Different, CommandFailed };
[[nodiscard]] Result<Verified> verifyHit(cache::Store& store, const Hit& hit, const CachedRun& run,
                                         const std::vector<std::string>& argv, const RootMap& map, const CommandContext& ctx,
                                         platform::ProcessResult& ran);

// A miss: runs the command and stores (and uploads) what it made. Returns the
// step's cache.log code; the command's output is in `ran`, not printed.
[[nodiscard]] Result<char> runAndStore(cache::Store& store, cache::Remote* remote, const fp::Hash256& k1, const CachedRun& run,
                                       const std::vector<std::string>& argv, const std::vector<std::string>& searchDirs,
                                       const RootMap& map, const CommandContext& ctx, platform::ProcessResult& ran);

// The key a precompiled header will have, when it was built before (in any
// folder) from what is on the disk now.
[[nodiscard]] std::optional<fp::Hash256> knownPchKey(cache::Store& store, cache::Remote* remote, const fp::Hash256& k1,
                                                     const CachedRun& run, const std::vector<std::string>& searchDirs,
                                                     const RootMap& map, FileFacts& files);

// An incremental link.exe takes a library member for unchanged when its object's
// time stamp (one second fine) is. True if the hit would replace a different
// object with the same stamp, compiled in that second in another checkout: a
// miss then, since a new compile gets a new stamp.
[[nodiscard]] bool linkerWouldMiss(const Hit& hit, const CachedRun& run);

// "g++ -> .o": the tool and the kind of output.
[[nodiscard]] std::string ruleClass(const CachedRun& run, const std::vector<std::string>& argv);

// Objects made with an MSVC precompiled header refer to its object's debug
// types by a signature that, without /Brepro, is new in every build of it.
// With another build link.exe drops their debug info (LNK4206), so what uses
// one is keyed by its bytes, not by what it was built from.
[[nodiscard]] inline bool pchKeyedByContent(const CachedRun& run) { return run.pch && run.deps == CachedRun::Deps::Msvc; }

// `<pch>.key` next to a precompiled header: what it hashes to (the key of the
// step that made it, or its digest), with the size and mtime of the file it
// speaks for.
void writePchKeys(const CachedRun& run, const fp::Hash256& key, const cache::ActionResult& result);
// platform::setMtime, for a file that may have such a key.
[[nodiscard]] bool setMtimeWithKey(const std::string& path, std::int64_t mtimeNs);

// Keys (K1) the restore phase already asked the remote for, without success:
// the wrappers of the same build need not ask again. Next to cache.log.
[[nodiscard]] std::filesystem::path remoteMissesFile(const std::string& log);

// After a remote failure, later actions skip the remote for a minute instead
// of each waiting for its timeout.
[[nodiscard]] bool remoteRecentlyDown(const std::filesystem::path& root);
void markRemoteDown(const std::filesystem::path& root, const std::string& error);

// An object that `cmakeplus ahead` compiled from exactly what this step would read now, put in place of its outputs.
struct Ahead {
    std::string depfile, output;
};
[[nodiscard]] std::optional<Ahead> takeAhead(const graph::Graph& g, const graph::Action& a, const Tools& tools);

}  // namespace cmakeplus::exec::detail
