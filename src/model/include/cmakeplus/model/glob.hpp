// Source globbing (Doc 16 §16.4): `*`, `**`, `?`; sorted results.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::model {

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
    std::vector<std::string> skipDirs{"out", ".cmakeplus", ".git", ".hg", ".svn"};
};

// Expands one pattern relative to `base`. Literal patterns (no glob
// characters) yield the file if it exists. Hidden directories (".name") are
// not descended into by `**`.
[[nodiscard]] GlobResult expandGlob(const std::filesystem::path& base, std::string_view pattern,
                                    const GlobOptions& opts);

}  // namespace cmakeplus::model
