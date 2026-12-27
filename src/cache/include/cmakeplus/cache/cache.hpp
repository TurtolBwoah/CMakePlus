// CMake+'s own action cache (Doc 7): a local content-addressed store (CAS)
// with an action cache (AC) and the manifests of two-level compile keys.
//
//   <root>/cas/<aa>/<digest>   blobs (outputs, captured stdout), verified on every read;
//                              <digest>.raw: the bare content, on disks where files
//                              can share theirs (writeBlob then copies nothing)
//   <root>/ac/<aa>/<key>       action results: output digests, exit code
//   <root>/mf/<aa>/<k1>        manifests: up to 8 candidate dependency sets per K1
//
// Writers write a blob before the AC entry that names it, so a reader never
// sees an AC entry whose blobs were not stored (eviction is a miss).
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/fp/hash.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::cache {

// Bumped whenever key composition or the entry formats change (Doc 7 §7.4):
// old entries then simply never match and age out.
// 2: blobs carry a codec byte (raw or zstd).
// 4: small outputs are kept in the action result; a precompiled header is
//    keyed by what it was built from.
inline constexpr std::string_view kSchema = "cmakeplus-cache-4";

// Blob file encoding (Doc 7 §7.4): one codec byte, then the content (0x00,
// raw) or a zstd frame of it (0x01, level 1, used above 4 KiB when smaller), or
// of more than 32 MiB several frames that decode on several cores (0x02).
// decodeBlob returns nullopt for an unknown codec or a damaged frame.
[[nodiscard]] std::string encodeBlob(std::string_view content);
[[nodiscard]] std::optional<std::string> decodeBlob(std::string_view file);

struct OutputEntry {
    std::string path;  // as the action names it (relative to the build's working folder)
    fp::Hash256 digest;
    std::uint64_t size = 0;
    bool executable = false;
    // A small output is kept here instead of in a blob of its own: one file
    // to open per hit instead of several.
    std::optional<std::string> content{};
    friend bool operator==(const OutputEntry&, const OutputEntry&) = default;
};
// An output is kept in the result when its encoded form is at most this long.
inline constexpr std::size_t kMaxInline = 8192;

struct ActionResult {
    std::vector<OutputEntry> outputs;
    std::optional<fp::Hash256> stdoutDigest;  // captured stdout+stderr, replayed on a hit
    int exitCode = 0;
    friend bool operator==(const ActionResult&, const ActionResult&) = default;
};

// One discovered dependency of a compile and how the compiler found it
// (Doc 7 §7.2): it was `relName` under search folder `searchIndex` of the
// command line; the folders before it must not hold a file of that name
// (a new shadowing header). searchIndex -1: found some other way, no check.
struct DepEntry {
    std::string path;
    int searchIndex = -1;
    std::string relName;
    friend bool operator==(const DepEntry&, const DepEntry&) = default;
};
using DepSet = std::vector<DepEntry>;

// Text forms of the entries (exposed for tests and the fuzzer).
[[nodiscard]] std::string encode(const ActionResult& r);
[[nodiscard]] std::optional<ActionResult> decodeActionResult(std::string_view text);
[[nodiscard]] std::string encode(const std::vector<DepSet>& manifest);
[[nodiscard]] std::optional<std::vector<DepSet>> decodeManifest(std::string_view text);

struct GcResult {
    std::uint64_t bytesBefore = 0, bytesAfter = 0;
    std::size_t entriesRemoved = 0, blobsRemoved = 0;
};

struct Usage {
    std::uint64_t bytes = 0;
    std::size_t blobs = 0, actions = 0, manifests = 0;
};

class Store {
public:
    explicit Store(std::filesystem::path root);
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    // Blobs. get verifies the digest; a mismatch deletes the blob and is a miss.
    // `raw`: keep it uncompressed where writeBlob can then share it.
    [[nodiscard]] diag::Result<fp::Hash256> putBlob(std::string_view content, bool raw = false);
    [[nodiscard]] std::optional<std::string> getBlob(const fp::Hash256& digest);
    // An output of an action result: small ones are kept in the result itself,
    // others become blobs. contentOf verifies the digest of both.
    [[nodiscard]] diag::Result<OutputEntry> putOutput(std::string path, std::string_view content, bool executable);
    [[nodiscard]] std::optional<std::string> contentOf(const OutputEntry& o);
    [[nodiscard]] bool hasBlob(const fp::Hash256& digest) const;
    // Writes a blob to `to` without holding it in memory; its digest is verified
    // first. False (and a damaged blob is deleted): `to` is left as it was.
    [[nodiscard]] bool writeBlob(const fp::Hash256& digest, const std::filesystem::path& to, bool executable);

    [[nodiscard]] diag::Result<void> putAction(const fp::Hash256& key, const ActionResult& r);
    // Also refreshes the entry's mtime (last use, for eviction).
    [[nodiscard]] std::optional<ActionResult> getAction(const fp::Hash256& key);

    [[nodiscard]] std::vector<DepSet> getManifest(const fp::Hash256& k1);
    // Adds `set` to the front of K1's manifest (kept to the 8 most recent sets).
    [[nodiscard]] diag::Result<void> addToManifest(const fp::Hash256& k1, const DepSet& set);

    [[nodiscard]] Usage usage() const;
    // Evicts least recently used AC and manifest entries until the store is
    // under 90% of `quota`, then deletes blobs no AC entry names that are
    // older than `grace` (protects concurrent writers, Doc 7 §7.4).
    [[nodiscard]] GcResult gc(std::uint64_t quota, std::chrono::seconds grace = std::chrono::hours(1));
    // Removes everything (quarantined rule classes too).
    [[nodiscard]] diag::Result<void> clear();

    // Rule classes the sampling verifier caught (Doc 7 §7.5): a cached
    // output differed from a fresh build. Caching stays off for the class
    // until `cmakeplus cache clear`; both copies are kept under
    // quarantine/<class>/ for a bug report.
    struct Quarantined {
        std::string ruleClass;      // "<tool> -> .<ext>"
        std::string output;         // the output that differed (first report)
        std::filesystem::path dir;  // quarantine/<id>/: what, cached-<name>, fresh-<name>
    };
    [[nodiscard]] diag::Result<void> quarantine(std::string_view ruleClass, std::string_view output,
                                                std::string_view cached, std::string_view fresh);
    [[nodiscard]] bool isQuarantined(std::string_view ruleClass) const;
    [[nodiscard]] std::vector<Quarantined> quarantined() const;

private:
    [[nodiscard]] std::filesystem::path pathOf(std::string_view area, const fp::Hash256& h) const;
    [[nodiscard]] std::filesystem::path rawPathOf(const fp::Hash256& h) const;
    [[nodiscard]] bool canClone();
    std::optional<bool> canClone_;
    std::filesystem::path root_;
};

// The cache folder: CMAKEPLUS_CACHE_DIR, else <user cache dir>/cmakeplus/cache/v1.
[[nodiscard]] std::optional<std::filesystem::path> defaultRoot();

// The quota in bytes: CMAKEPLUS_CACHE_MAX_SIZE ("500M", "10G", bytes), else 10 GiB.
[[nodiscard]] std::uint64_t quotaBytes();
[[nodiscard]] std::optional<std::uint64_t> parseSize(std::string_view s);

// Dependencies a compile reported. Make-style depfile (GCC, Clang): every
// prerequisite of the first rule. MSVC /showIncludes: the lines that start
// with `prefix` (trimmed); `rest` receives the other lines (what the user sees).
[[nodiscard]] std::vector<std::string> parseDepfile(std::string_view text);
[[nodiscard]] std::vector<std::string> parseShowIncludes(std::string_view output, std::string_view prefix,
                                                         std::string* rest = nullptr);

// Include search folders of a compile command line, in search order
// (-iquote, -I, -isystem, -idirafter; /I, /external:I, -imsvc).
[[nodiscard]] std::vector<std::string> includeSearchDirs(const std::vector<std::string>& argv);

// A dependency with its include-resolution constraint (see DepEntry).
// One entry per search folder that holds the header (at least one entry):
// with src/ and src/inc/ both searched, src/inc/a.h is "inc/a.h" or "a.h".
[[nodiscard]] std::vector<DepEntry> describeDep(const std::string& path, const std::vector<std::string>& searchDirs);

}  // namespace cmakeplus::cache
