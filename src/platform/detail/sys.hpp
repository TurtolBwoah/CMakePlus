// Private: per-OS primitives used by the portable parts of `platform`.
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <filesystem>
#include <string_view>

namespace cmakeplus::platform::detail {

unsigned long currentProcessId() noexcept;

// Atomically replaces `to` with `from` (same directory), durably.
diag::Result<void> replaceFile(const std::filesystem::path& from, const std::filesystem::path& to);

// Writes what `next` gives to the new file `tmp` and renames it over `to`; nothing is
// flushed. `tmp` is gone afterwards, also after a failure.
diag::Result<void> writeAndRename(const std::filesystem::path& tmp, const std::filesystem::path& to,
                                  const NextBytes& next, bool executable);

// Makes the new file `tmp` share the contents of `from`, and renames it over
// `to`. False, with nothing changed, where the disk cannot do that.
bool cloneAndRename(const std::filesystem::path& from, const std::filesystem::path& tmp, const std::filesystem::path& to,
                    bool executable);

}  // namespace cmakeplus::platform::detail
