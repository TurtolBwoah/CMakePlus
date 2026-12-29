// MSVC's objects in a cache that several folders share ([cache] portable).
// With /d1trimfile their debug info names the project's files relative to its
// root. The cache keeps them that way; on the disk the names are absolute, as
// debuggers need them, and an object made with a precompiled header refers to
// the object of the one in this folder.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace windhover::exec {

// The object with file names below `root`, itself at `path` there; `pchDir`: the folder of the
// precompiled header it was made with, or empty. nullopt: nothing to change.
[[nodiscard]] std::optional<std::string> localObject(std::string_view object, std::string_view root, std::string_view path,
                                                     std::string_view pchDir = {});

// cl gives every build of a precompiled header a new signature, and link.exe
// drops the debug info of objects made with another (LNK4206). This one
// replaces it, in the header's own object and in those made with it, and gives
// the symbol by which they ask for that object a name without its folder.
void signObject(std::string& object, std::uint32_t signature);

// Whether two objects hold the same code and data: debug info, which names the
// folder the compiler ran in, and time stamps do not count.
[[nodiscard]] bool sameCode(std::string_view a, std::string_view b);

}  // namespace windhover::exec
