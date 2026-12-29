// Windhover patch: see thin_archive.cc.
#ifndef NINJA_THIN_ARCHIVE_H_
#define NINJA_THIN_ARCHIVE_H_

#include <string>
#include <vector>

/// Writes the same bytes as `ar qcsDT <archive> <objects>` (or `llvm-ar qcsD
/// --thin`) into a new file. False, with no file left behind, when that takes
/// ar itself: LTO objects, other formats, a failed write.
bool WriteThinArchive(const std::string& archive, const std::vector<std::string>& objects);

#endif  // NINJA_THIN_ARCHIVE_H_
