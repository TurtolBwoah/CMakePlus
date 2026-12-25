// Private: per-OS primitives used by the portable parts of `platform`.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <filesystem>
#include <string_view>

namespace cmakeplus::platform::detail {

unsigned long currentProcessId() noexcept;

// Atomically replaces `to` with `from` (same directory), durably.
diag::Result<void> replaceFile(const std::filesystem::path& from, const std::filesystem::path& to);

// Writes `bytes` to the new file `tmp` and renames it over `to`; nothing is
// flushed. `tmp` is gone afterwards, also after a failure.
diag::Result<void> writeAndRename(const std::filesystem::path& tmp, const std::filesystem::path& to,
                                  std::string_view bytes, bool executable);

}  // namespace cmakeplus::platform::detail
