// Private to exec: one step against Windhover's own cache, shared by the
// `__cache` wrapper (cached.cpp) and the restore phase that runs inside
// windhover before Ninja starts (restore.cpp).
#pragma once

#include <windhover/cache/cache.hpp>
#include <windhover/cache/remote.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/channel.hpp>
#include <windhover/platform/process.hpp>

#include <array>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace windhover::exec::detail {

// The files graph::plan writes that include others by absolute path.
[[nodiscard]] bool isOwnWrapper(std::string_view path, std::string_view content);

// Content hashes and existence of files, each asked of the disk once. Safe to
// share between threads. A precompiled header with a valid key file (see
// writePchKeys) hashes to that key: what it was built from, not its bytes,
// which differ from build to build and from folder to folder. MSVC's hashes to
// its bytes (see pchKeyedByContent).
// In portable mode (`root` given) the project root in windhover's own wrapper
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
    // cl's messages and lists of headers: `D:\one\src\a.h`, in any case.
    [[nodiscard]] std::string outputToPortable(std::string_view s) const;
    [[nodiscard]] std::string outputToLocal(std::string_view s) const;
};
// For the current folder, which is the project root for every step.
[[nodiscard]] RootMap rootMapFor(bool portable);

struct Hit {
    fp::Hash256 key;  // K1 (declared inputs) or K2 (compiles)
    cache::ActionResult result;
    // Of result.outputs, verified. nullopt: large and still in the store, where
    // restore() takes it from; loadContents() reads them.
    std::vector<std::optional<std::string>> contents;
    std::string stdoutText;
    bool remote = false;
    std::uint64_t downloaded = 0;  // bytes
    bool withPch = true;  // false: a placeholder will do for a precompiled header
};

[[nodiscard]] bool loadContents(cache::Store& store, Hit& hit);

[[nodiscard]] fp::Hash256 firstKey(const CachedRun& r, FileFacts& files);
// K2 for a candidate dependency set, or nullopt when a file is missing or a
// header that would now shadow one of them exists (include resolution changed).
[[nodiscard]] std::optional<fp::Hash256> secondKey(const fp::Hash256& k1, const cache::DepSet& set, const std::vector<std::string>& searchDirs,
                                                   const RootMap& map, FileFacts& files);
[[nodiscard]] std::vector<std::string> searchDirsFor(const CachedRun& run, const std::vector<std::string>& argv);
// `withPch`: see Hit::withPch.
[[nodiscard]] std::optional<Hit> lookupLocal(cache::Store& store, const fp::Hash256& k1, const CachedRun& run,
                                             const std::vector<std::string>& searchDirs, const RootMap& map, FileFacts& files,
                                             bool withPch = true);
[[nodiscard]] std::optional<Hit> lookupRemote(cache::Remote& remote, cache::Store& store, const fp::Hash256& k1,
                                              const CachedRun& run, const std::vector<std::string>& searchDirs,
                                              const RootMap& map, FileFacts& files);

// Writes a hit's outputs (a placeholder without Hit::withPch); the depfile only `withDepfile`.
[[nodiscard]] Result<void> restore(cache::Store& store, const Hit& hit, const CachedRun& run, const RootMap& map, bool withDepfile);

// How a step's own command runs: the wrapper inherits everything from Ninja;
// inside windhover the environment must be given.
struct CommandContext {
    std::optional<platform::Environment> env;
    bool stableAddresses = false;
};
// Runs the command; files in run.preserve keep their mtime when unchanged.
// `portable` gets the objects as the cache keeps them, where they differ from the files.
[[nodiscard]] Result<platform::ProcessResult> runCommand(const CachedRun& run, const std::vector<std::string>& argv,
                                                         const CommandContext& ctx, std::map<std::string, std::string>* portable = nullptr);

// The sampling verifier (Doc 7 §7.5): whether this hit is one to check, and
// the check: runs the command, compares, and leaves the cached bytes in
// place. A difference is reported and quarantines the step's rule class.
[[nodiscard]] bool shouldVerify(const CachedRun& run, bool remoteHit);
enum class Verified : std::uint8_t { Same, Different, CommandFailed };
// (The hit's contents must be loaded.)
[[nodiscard]] Result<Verified> verifyHit(cache::Store& store, const Hit& hit, const CachedRun& run,
                                         const std::vector<std::string>& argv, const RootMap& map, const CommandContext& ctx,
                                         platform::ProcessResult& ran);

// A miss: runs the command and stores (and uploads) what it made. Returns the
// step's cache.log code; the command's output is in `ran`, not printed.
[[nodiscard]] Result<char> runAndStore(cache::Store& store, cache::Remote* remote, const fp::Hash256& k1, const CachedRun& run,
                                       const std::vector<std::string>& argv, const std::vector<std::string>& searchDirs,
                                       const RootMap& map, const CommandContext& ctx, platform::ProcessResult& ran);

// Uploads a stored result (blobs, then the result). `contents`: of its outputs.
bool upload(cache::Remote* remote, const fp::Hash256& key, const cache::ActionResult& result, const std::vector<std::string>& contents,
            const std::string& output);

// An optimized Clang compile in two halves (ir.cpp), or nullopt for others.
struct IrCompile {
    std::vector<std::string> front, back;  // the commands
    std::string ir, object;
};
[[nodiscard]] std::optional<IrCompile> splitCompile(const CachedRun& run, const std::vector<std::string>& argv);
// `skipped`: the second half was not needed.
[[nodiscard]] Result<platform::ProcessResult> runSplit(cache::Store& store, cache::Remote* remote, const CachedRun& run, const IrCompile& c,
                                                       const CommandContext& ctx, bool& skipped);

// The key a precompiled header will have, when it was built before (in any
// folder) from what is on the disk now, and the headers it reads.
[[nodiscard]] std::optional<std::pair<fp::Hash256, cache::DepSet>> knownPchKey(cache::Store& store, cache::Remote* remote, const fp::Hash256& k1,
                                                     const CachedRun& run, const std::vector<std::string>& searchDirs,
                                                     const RootMap& map, FileFacts& files);

// An incremental link.exe takes a library member for unchanged when its object's
// time stamp (one second fine) is. True if the hit would replace a different
// object with the same stamp, compiled in that second in another checkout: a
// miss then, since a new compile gets a new stamp.
[[nodiscard]] bool linkerWouldMiss(const Hit& hit, const CachedRun& run);

// Asks the build's Helpers (helpers.cpp) about a step that is not cached:
// "stored" (look it up again) or anything else (run it).
[[nodiscard]] std::string askForPlace(platform::Channel& helpers, const std::string& output, const fp::Hash256& k1);

// "g++ -> .o": the tool and the kind of output.
[[nodiscard]] std::string ruleClass(const CachedRun& run, const std::vector<std::string>& argv);

// Objects made with an MSVC precompiled header refer to its object's debug
// types by a signature that, without /Brepro, is new in every build of it.
// With another build link.exe drops their debug info (LNK4206), so what uses
// one is keyed by its bytes, not by what it was built from. With portable keys
// the signature comes from that key instead (objects.hpp). MSVC's modules
// always go by their bytes.
[[nodiscard]] bool pchKeyedByContent(const CachedRun& run);
// cl with portable keys: objects on the disk are not quite those in the cache.
[[nodiscard]] inline bool localizesObjects(const CachedRun& run) { return run.portable && run.deps == CachedRun::Deps::Msvc; }
// An MSVC precompiled header only works in its folder, but its object and what
// is compiled with it work in all: other folders share those.
[[nodiscard]] inline bool sharesPchObject(const CachedRun& run) { return run.pch && localizesObjects(run) && !pchKeyedByContent(run); }
[[nodiscard]] bool isPch(std::string_view path);

// `<pch>.key` next to a precompiled header: what it hashes to (the key of the
// step that made it, or its digest), with the size and mtime of the file it
// speaks for.
void writePchKeys(const CachedRun& run, const fp::Hash256& key, const cache::ActionResult& result);
// Changes a file's mtime; a key file that spoke for it still does.
[[nodiscard]] bool setPchMtime(const std::string& path, std::int64_t mtime);

// GCC's precompiled headers take hundreds of MB, and a build whose compiles are
// all cached reads none of them. The restore phase then leaves a placeholder:
// a small file, with a valid key file, that says where the header's file is.
// It is filled in (keeping its mtime) before the first compile that reads it.
// `result` may be empty: the header's key is known, but not its file.
[[nodiscard]] Result<void> writePlaceholders(const CachedRun& run, const fp::Hash256& key, const RootMap& map,
                                             const cache::ActionResult& result);
[[nodiscard]] bool isPlaceholder(const std::string& path);
// Also the headers it adds to. True if `path` can be read now; false when the
// cache no longer has it: it must be made again.
[[nodiscard]] bool fillPlaceholder(cache::Store& store, const std::string& path, cache::Remote* remote = nullptr);

// Keys (K1) the restore phase already asked the remote for, without success:
// the wrappers of the same build need not ask again. Next to cache.log.
[[nodiscard]] std::filesystem::path remoteMissesFile(const std::string& log);

void markRemoteDown(const std::filesystem::path& root, const std::string& error);

// An object that `wind ahead` compiled from exactly what this step would read now, put in place of its outputs.
struct Ahead {
    std::string depfile, output;
};
[[nodiscard]] std::optional<Ahead> takeAhead(const graph::Graph& g, const graph::Action& a, const Tools& tools);

}  // namespace windhover::exec::detail
