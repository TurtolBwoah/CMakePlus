// Private: the on-disk toolchain discovery cache (Doc 8 §8.1).
//
// A record is valid as long as every file it lists still has the recorded size
// and mtime. That makes re-validation a handful of stats on the no-op path,
// instead of running vswhere/vcvarsall (seconds) or hashing compilers.
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/toolchain/toolchain.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cmakeplus::toolchain::detail {

struct FileStamp {
    std::string path;
    std::uint64_t size = 0;
    std::int64_t mtimeNs = 0;
};

struct CacheRecord {
    std::vector<FileStamp> stamps;
    std::map<std::string, std::string> fields;
    std::vector<std::pair<std::string, std::string>> env;

    [[nodiscard]] std::string field(const std::string& k) const {
        auto it = fields.find(k);
        return it == fields.end() ? std::string() : it->second;
    }
};

[[nodiscard]] std::optional<CacheRecord> loadCache(const std::filesystem::path& file);
[[nodiscard]] diag::Result<void> storeCache(const std::filesystem::path& file, const CacheRecord& rec);
[[nodiscard]] bool stampsValid(const CacheRecord& rec);
// Where all of the user's projects share the record that a project keeps in
// `cacheFile` (Doc 8 §8.1); `key` is what the search for the compiler found.
[[nodiscard]] std::optional<std::filesystem::path> sharedCacheFile(const std::filesystem::path& cacheFile,
                                                                   const std::vector<std::string>& key);
// Stores the record of `from` as `to`, with the plugin for precompiled headers that lies next to it.
[[nodiscard]] diag::Result<void> copyRecord(CacheRecord rec, const std::filesystem::path& from,
                                            const std::filesystem::path& to);
// Takes over the shared record if its files are unchanged.
void copyShared(const std::optional<std::filesystem::path>& shared, const std::filesystem::path& cacheFile);
[[nodiscard]] std::optional<FileStamp> stamp(const std::filesystem::path& p);

// Hash of a set of files' contents plus extra strings, for fingerprints.
[[nodiscard]] diag::Result<fp::Hash256> fingerprintFiles(const std::vector<std::string>& files,
                                                         const std::vector<std::pair<std::string, std::string>>& extra);

[[nodiscard]] diag::Result<MsvcInstall> discoverMsvcInstall(const DiscoveryRequest& req);
[[nodiscard]] diag::Result<std::unique_ptr<Toolchain>> discoverMsvc(const DiscoveryRequest& req);
[[nodiscard]] diag::Result<std::unique_ptr<Toolchain>> discoverClangCl(const DiscoveryRequest& req,
                                                                       const std::filesystem::path* binDir = nullptr);
// `intel`: Intel's icpx and icx, which are Clang (Family::Clang).
[[nodiscard]] diag::Result<std::unique_ptr<Toolchain>> discoverGcc(Family family, const DiscoveryRequest& req,
                                                                   const std::filesystem::path* binDir = nullptr, bool intel = false);

// Builds GccInstall::pchPlugin in `dir`, using `tmp` for its files, and tries it
// on a small precompiled header. Returns its file name; empty when that fails (a GCC without plugins, a noexec folder).
[[nodiscard]] std::string buildPchPlugin(const std::string& cxx, const fp::Hash256& compiler,
                                         const std::filesystem::path& dir, const std::filesystem::path& tmp);

// The first -fuse-ld value of `candidates` ("" = the compiler default) that
// links a program compiled with `flags` which then runs (if it `runs` here); nullopt if none does.
[[nodiscard]] std::optional<std::string> probeLinker(const std::string& cxx, const std::vector<std::string>& candidates,
                                                     const std::vector<std::string>& flags,
                                                     const std::filesystem::path& dir, bool runs = true);
// The compiler for DiscoveryRequest::platform; without one, Xcode's for this Mac.
[[nodiscard]] diag::Result<std::unique_ptr<Toolchain>> discoverPlatform(const DiscoveryRequest& req);

// Parses a captured `set` listing ("KEY=VALUE" lines) into a sorted environment.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> parseSetOutput(std::string_view text);
// Extracts the /showIncludes prefix from a probe compile's output.
[[nodiscard]] std::optional<std::string> parseShowIncludesPrefix(std::string_view output,
                                                                 std::string_view headerName);
// Extracts "19.44.35207" from the cl.exe banner.
[[nodiscard]] std::optional<std::string> parseClVersion(std::string_view output);
// Extracts "19.1.5" from `clang-cl --version`.
[[nodiscard]] std::optional<std::string> parseClangVersion(std::string_view output);
// UTF-16LE bytes (as produced by `cmd /u`) to UTF-8.
[[nodiscard]] std::string utf16leToUtf8(std::string_view bytes);

}  // namespace cmakeplus::toolchain::detail
