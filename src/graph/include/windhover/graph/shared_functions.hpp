// One owner per repeated function (Doc 19): every object that uses an inline
// function or a template instantiation normally holds a copy, and the linker
// keeps one. Windhover Clang can leave out the copies that another object of the
// same link is known to define (tools/clang-fork/patches).
#pragma once

#include <windhover/graph/graph.hpp>

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::graph {

// Objects that are always linked together and hold the same kind of code, so
// that one of them can define a function for all.
struct ShareGroup {
    std::vector<std::uint32_t> compiles;  // indexes into the actions
    bool archived = false;  // a static library: a link takes an object only when it needs one of its symbols
};
[[nodiscard]] std::vector<ShareGroup> shareGroups(std::span<const Action> actions, std::span<const Artifact> artifacts,
                                                  const GraphMeta& meta);

// Whether some compiles of this graph leave functions out.
[[nodiscard]] bool sharesFunctions(const Graph& g);

// What the compiler looks up: the first 8 bytes of the BLAKE3 of a symbol name.
[[nodiscard]] std::uint64_t functionHash(std::string_view symbol);

// The name of a compile's object in model::SharedFunctions.
[[nodiscard]] std::string shareName(const Action& compile, std::span<const Artifact> artifacts, const GraphMeta& meta);

using FunctionsByObject = std::map<std::string, std::vector<std::uint64_t>>;
// One object per line, its functions indented below it. `parse` skips what it does not know.
[[nodiscard]] std::string serializeFunctions(const FunctionsByObject& f);
[[nodiscard]] FunctionsByObject parseFunctions(std::string_view text);

}  // namespace windhover::graph
