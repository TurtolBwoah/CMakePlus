// Path normalization and interning.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cmakeplus::fp {

// Lexically normalizes a path without touching the file system:
//  - '\' becomes '/', repeated separators collapse;
//  - '.' segments are removed and 'x/..' pairs resolved;
//  - a leading '..' is kept for relative paths and dropped above a root;
//  - case is preserved; a trailing separator is removed (except for roots).
// Windows roots ("C:/", "//server/share/") and POSIX "/" are recognized on
// every platform so the function is deterministic and testable everywhere.
[[nodiscard]] std::string normalizePath(std::string_view path);

// True for "/x", "C:/x", "C:\x", "//server/x".
[[nodiscard]] bool isAbsolutePath(std::string_view path) noexcept;

// Joins and normalizes. If `rel` is absolute it is returned normalized.
[[nodiscard]] std::string joinPath(std::string_view base, std::string_view rel);

// Makes `path` relative to `base` when it lies under it (both normalized,
// comparison case-insensitive if `caseInsensitive`). Otherwise returns `path`.
[[nodiscard]] std::string relativeTo(std::string_view path, std::string_view base,
                                     bool caseInsensitive);

// Strong id for an interned path.
struct PathId {
    std::uint32_t v = UINT32_MAX;
    [[nodiscard]] bool valid() const noexcept { return v != UINT32_MAX; }
    friend bool operator==(PathId, PathId) = default;
    friend auto operator<=>(PathId, PathId) = default;
};

// Interns normalized paths; equal (normalized) paths get equal ids. Lookups
// fold case when `caseInsensitive` is set (Windows), but the first spelling
// seen is the one stored and returned.
class PathTable {
public:
    explicit PathTable(bool caseInsensitive) : caseInsensitive_(caseInsensitive) {}

    PathId intern(std::string_view path);
    [[nodiscard]] PathId find(std::string_view path) const;
    [[nodiscard]] const std::string& str(PathId id) const { return paths_.at(id.v); }
    [[nodiscard]] std::size_t size() const noexcept { return paths_.size(); }

private:
    [[nodiscard]] std::string key(std::string_view normalized) const;

    bool caseInsensitive_;
    std::vector<std::string> paths_;
    std::unordered_map<std::string, std::uint32_t> index_;
};

// Case-folds ASCII letters (sufficient for path comparisons of the kind NTFS
// does for ASCII; non-ASCII names compare exactly).
[[nodiscard]] std::string asciiLower(std::string_view s);

// Replaces every occurrence of `root` in `text` that ends a path component
// (followed by '/', '\\', '=', '"', whitespace or the end) with `token`. Used
// for portable cache keys and depfiles (Doc 7 §7.6): mapRoot(x, root, "$SRC"),
// and back with mapRoot(y, "$SRC", root).
[[nodiscard]] std::string mapRoot(std::string_view text, std::string_view root, std::string_view token);

}  // namespace cmakeplus::fp
