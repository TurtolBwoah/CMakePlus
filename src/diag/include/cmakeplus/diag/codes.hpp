// The error index: a longer explanation for every diagnostic code, shown by
// `cmakeplus explain <code>` (like `rustc --explain`). tools/check_codes.py
// checks that every code the sources use has an entry.
#pragma once

#include <span>
#include <string_view>

namespace cmakeplus::diag {

struct CodeInfo {
    std::string_view code;   // "E0101", "W0301"
    std::string_view title;  // one line
    std::string_view text;   // what it means and how to fix it; may contain newlines
};

// Every entry, sorted by code.
[[nodiscard]] std::span<const CodeInfo> codeIndex() noexcept;
// The entry for `code` (case-insensitive), or nullptr.
[[nodiscard]] const CodeInfo* findCode(std::string_view code) noexcept;
// True for text shaped like a code: E or W and four digits.
[[nodiscard]] bool looksLikeCode(std::string_view s) noexcept;

}  // namespace cmakeplus::diag
