// Runs a program and tells which of its functions it entered.
#pragma once

#include <string>
#include <vector>

namespace cmakeplus::platform {

#if defined(__linux__) && defined(__x86_64__)
[[nodiscard]] inline bool hasBreakpoints() { return true; }
// `cmakeplus __footprint <names file> <program> [<argument>...]`: runs the
// program, appends the names of the functions it entered to the file (one per
// line, "?" when that is not known), and ends as the program did.
[[nodiscard]] int runWithBreakpoints(const std::string& namesFile, const std::vector<std::string>& command);
#else
[[nodiscard]] inline bool hasBreakpoints() { return false; }
inline int runWithBreakpoints(const std::string&, const std::vector<std::string>&) { return 127; }
#endif

}  // namespace cmakeplus::platform
