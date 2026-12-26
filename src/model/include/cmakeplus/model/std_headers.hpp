#pragma once
// The standard library headers a source includes, for `std_pch = true`
// (Doc 18 L6), and the lint behind `cmakeplus check --std-pch`.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::model {

struct ScanTarget;  // project_pch.hpp

// True for the headers of the C++ standard library (C++23), including the
// <cxxx> wrappers of the C library. Not the <xxx.h> C headers.
[[nodiscard]] bool isStandardHeader(std::string_view name) noexcept;

// The standard headers named by `#include <...>` lines of `text`, in order of
// first appearance. Lines inside block comments are skipped; conditional
// inclusion is not evaluated (a header under #if counts).
[[nodiscard]] std::vector<std::string> standardIncludes(std::string_view text);

// The other `#include` lines: headers of the project or of packages.
struct IncludeLine {
    std::string name;
    bool quoted = false;  // "name", looked up next to the including file first
};
[[nodiscard]] std::vector<IncludeLine> projectIncludes(std::string_view text);

// True when `text` defines or undefines a macro that changes what the standard
// headers declare (_GLIBCXX_DEBUG, _USE_MATH_DEFINES, private): it must stay
// ahead of them, so `[defaults] std_pch` leaves out the sources that read it.
// Lines that are not read on `target` do not count, and macros that only
// Microsoft's library knows count only there.
[[nodiscard]] bool definesLibraryMacro(std::string_view text, const ScanTarget& target);

// The macros that `text` defines, anywhere (macroId, project_pch.hpp).
[[nodiscard]] std::vector<std::uint64_t> definedMacros(std::string_view text);
// Those among them that only turn off deprecation warnings of Microsoft's
// library, such as _CRT_SECURE_NO_WARNINGS. A precompiled header does the same
// for all its sources.
[[nodiscard]] std::vector<std::string> quietMacros(std::string_view text);

// A preprocessor line that comes before the last standard include of a file:
// with the standard headers force-included it would run after them instead,
// which can change what they declare (e.g. _USE_MATH_DEFINES before <cmath>).
struct StdPchHazard {
    int line = 0;          // 1-based
    std::string text;      // the directive, trimmed
    std::string header;    // the standard include it precedes
};
[[nodiscard]] std::vector<StdPchHazard> stdPchHazards(std::string_view text);

}  // namespace cmakeplus::model
