// File-system helpers. All functions take UTF-8 aware std::filesystem paths
// and return diag::Result for every expected failure.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace cmakeplus::platform {

using diag::Result;
namespace fs = std::filesystem;

// Reads a whole file as bytes.
[[nodiscard]] Result<std::string> readFile(const fs::path& p);

// Writes `bytes` to `p` atomically: a temp file in the same directory, flushed,
// then renamed over the target (MoveFileExW with REPLACE_EXISTING |
// WRITE_THROUGH on Windows, rename(2) on POSIX). Readers see either the old or
// the new content, never a partial file. Creates parent directories.
[[nodiscard]] Result<void> atomicWrite(const fs::path& p, std::string_view bytes);

// atomicWrite without flushing to the disk, for files that are checked when
// read or can be made again (cache entries, restored build outputs): after a
// power cut the file may be empty or partial. `executable` adds the POSIX
// execute bits before the file appears.
[[nodiscard]] Result<void> atomicWriteUnflushed(const fs::path& p, std::string_view bytes, bool executable = false);

// The same for content that comes in pieces: `next` returns the next one, an
// empty one at the end, or nullopt to give up (`p` is then left as it was).
using NextBytes = std::function<std::optional<std::string_view>()>;
[[nodiscard]] Result<void> atomicWriteUnflushed(const fs::path& p, const NextBytes& next, bool executable = false);

// Replaces `to` with a copy of `from` that shares its contents on the disk until
// one of them is written to (Btrfs, XFS, Windows Dev Drives). False, with
// nothing changed, where the disk cannot do that.
[[nodiscard]] bool cloneFile(const fs::path& from, const fs::path& to, bool executable = false);

// Like atomicWrite, but leaves the file (and its mtime) untouched when it
// already holds exactly `bytes`. Returns true if the file was written.
[[nodiscard]] Result<bool> writeIfChanged(const fs::path& p, std::string_view bytes);

struct FileStat {
    bool exists = false;
    bool isDirectory = false;
    std::uint64_t size = 0;
    std::int64_t mtimeNs = 0;  // nanoseconds since an unspecified epoch
};

[[nodiscard]] FileStat statFile(const fs::path& p) noexcept;

// A file's identity and change signature (Doc 6 §6.4). `changeNs` is the
// inode/NTFS change time, which ordinary APIs cannot set back (unlike the
// mtime); `fileId` changes when a file is replaced by rename. Two equal
// signatures mean "unchanged" for the input pre-pass.
struct FileSig {
    bool exists = false;
    std::uint64_t size = 0;
    std::int64_t mtimeNs = 0;
    std::int64_t changeNs = 0;
    std::uint64_t fileId = 0;
    friend bool operator==(const FileSig&, const FileSig&) = default;
};
[[nodiscard]] FileSig fileSignature(const fs::path& p) noexcept;

// Splits [0, n) into ranges and calls `work(from, to)` for them on several
// threads (one when n is small); returns when all are done. For checking many
// files: the kernel answers in parallel (Doc 19 P10). A thread starts for at
// least `perThread` items: a few when each takes long.
void forEachRange(std::size_t n, const std::function<void(std::size_t, std::size_t)>& work, std::size_t perThread = 256);

// Sets a file's modification time (used to preserve an import library's mtime
// when its content did not change).
[[nodiscard]] Result<void> setMtime(const fs::path& p, std::int64_t mtimeNs);

// Converts a path to a UTF-8 string with forward slashes.
[[nodiscard]] std::string toUtf8(const fs::path& p);
// Converts a UTF-8 string to a path (correct on Windows, where the native
// encoding is UTF-16).
[[nodiscard]] fs::path fromUtf8(std::string_view s);

// Prefixes absolute Windows paths longer than MAX_PATH with \\?\ so the Win32
// file APIs accept them. Identity on POSIX.
[[nodiscard]] fs::path longPathSafe(const fs::path& p);

// The running executable, and the directory containing it.
[[nodiscard]] Result<fs::path> executablePath();
[[nodiscard]] Result<fs::path> executableDir();

// The per-user cache root: %LOCALAPPDATA%\cmakeplus on Windows,
// $XDG_CACHE_HOME/cmakeplus or ~/.cache/cmakeplus elsewhere.
[[nodiscard]] std::optional<fs::path> userCacheDir();

}  // namespace cmakeplus::platform
