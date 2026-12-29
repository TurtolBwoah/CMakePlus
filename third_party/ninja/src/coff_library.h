// Windhover patch: see coff_library.cc.
#ifndef NINJA_COFF_LIBRARY_H_
#define NINJA_COFF_LIBRARY_H_

#include <string>
#include <vector>

/// Writes the static library that lib.exe or llvm-lib make of the objects.
/// False, with no file left behind, when that takes the tool itself: /GL and
/// LLVM bitcode objects, import objects, other formats, a failed write.
bool WriteCoffLibrary(const std::string& library, const std::vector<std::string>& objects);

#endif  // NINJA_COFF_LIBRARY_H_
