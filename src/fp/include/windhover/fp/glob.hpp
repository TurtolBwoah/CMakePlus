// Source globbing (Doc 16 §16.4): `*`, `**`, `?`; sorted results.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace windhover::fp {

// Matches a '/'-separated relative path against a glob pattern.
//   *   any run of characters within one segment
//   ?   one character within a segment
//   **  any number of whole segments (including zero)
[[nodiscard]] bool globMatch(std::string_view pattern, std::string_view path, bool caseInsensitive);

// True if the pattern contains glob metacharacters.
[[nodiscard]] bool hasGlobChars(std::string_view pattern) noexcept;

// Editor and OS junk that never counts as a source: "*~", ".#*", "#*#",
// "*.swp", "*.swo", ".DS_Store", "4913" (vim's write test file).
[[nodiscard]] bool isDefaultExcluded(std::string_view fileName) noexcept;

struct GlobResult {
    std::vector<std::string> files;        // relative to the base, '/'-separated, sorted
    std::vector<std::string> directories;  // every directory that was listed (relative)
};

struct GlobOptions {
    bool caseInsensitive = false;
    // Top-level directory names never entered by a walk (build outputs, VCS).
    std::vector<std::string> skipDirs{"out", ".windhover", ".windhover-import", ".kestrel", ".cmakeplus", ".git", ".hg", ".svn"};
};

// The folders listed so far, for a caller that expands many globs over the
// same tree at one moment: each folder is then read once.
class DirListings {
public:
    struct Entry {
        std::string name;
        bool isDirectory = false;  // else a regular file; nothing else is listed
    };
    // Empty when the folder cannot be read. Valid until the object goes away.
    [[nodiscard]] const std::vector<Entry>& of(const std::filesystem::path& dir);

private:
    std::unordered_map<std::string, std::vector<Entry>> dirs_;
};

// Expands one pattern relative to `base`. Literal patterns (no glob
// characters) yield the file if it exists. Hidden directories (".name") are
// not descended into by `**`.
[[nodiscard]] GlobResult expandGlob(const std::filesystem::path& base, std::string_view pattern,
                                    const GlobOptions& opts, DirListings* listings = nullptr);

}  // namespace windhover::fp
