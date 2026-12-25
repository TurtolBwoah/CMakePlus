// The checksums of source files in MSVC's debug info. cl writes a SHA-256 of
// every source and header into each object (/Z7), the librarian and the linker
// copy it into the library and the PDB, and a debugger warns when the file on
// disk has another one. After an edit that only touched comments, writing the
// new checksum over the old one replaces compiling and linking again.
#pragma once

#include <cmakeplus/graph/graph.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::exec {

// The SHA-256 checksums (32 raw bytes) that a COFF object made with /Z7
// records for `file`, an absolute path. False when the object cannot be read
// or has another kind of checksum for it.
[[nodiscard]] bool sourceChecksums(std::string_view object, std::string_view file, std::vector<std::string>& out);

// The positions of the 32 bytes `what` in `bytes`, in the order in which they
// have to be written: one run per piece. In a PDB, whose streams are cut into
// blocks, one checksum can lie in two pieces.
struct Piece {
    std::size_t at = 0;    // in the file
    std::size_t from = 0;  // in the checksum
    std::size_t size = 0;
};
[[nodiscard]] std::vector<Piece> findChecksum(std::string_view bytes, std::string_view what);

struct ChecksumEdit {
    std::string file;                      // absolute
    std::vector<graph::ActionId> readers;  // the compiles that read it
};
// Brings the checksums of `edits` up to date in the readers' objects and in
// the libraries and PDBs made from them, keeping the files' mtimes. False when
// that is not possible: the readers have to compile again then.
[[nodiscard]] bool updateChecksums(const graph::Graph& g, const std::vector<ChecksumEdit>& edits);

}  // namespace cmakeplus::exec
