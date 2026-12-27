// Moves line numbers in the debug information of objects that are otherwise
// what a compile would make (docs/design/adr-011-header-edits.md).
#pragma once

#include <cmakeplus/fp/decls.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cmakeplus::exec {

// Whether the object defines one of these functions; true when that is not known.
[[nodiscard]] bool definesAny(const std::string& object, const std::vector<fp::Body>& functions);

struct LineMove {
    std::string path;                         // absolute
    const std::vector<std::uint32_t>* lines;  // old line -> new line, 0: gone
};
// The files (the object, its .dwo) with new content after the move; empty when
// nothing in them moves. nullopt: the object has to be compiled, because it
// refers to a line that is gone or is not understood. ELF, 64 bit, DWARF 4 and 5.
[[nodiscard]] std::optional<std::vector<std::pair<std::string, std::string>>> moveLines(const std::string& object, const std::string& dwo,
                                                                                        const std::string& directory,
                                                                                        const std::vector<LineMove>& moves);

}  // namespace cmakeplus::exec
