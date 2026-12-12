// Private: per-OS primitives used by the portable parts of `platform`.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <filesystem>

namespace cmakeplus::platform::detail {

unsigned long currentProcessId() noexcept;

// Atomically replaces `to` with `from` (same directory), durably.
diag::Result<void> replaceFile(const std::filesystem::path& from, const std::filesystem::path& to);

}  // namespace cmakeplus::platform::detail
