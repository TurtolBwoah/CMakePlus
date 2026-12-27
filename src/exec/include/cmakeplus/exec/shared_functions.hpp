// The object-file side of one owner per repeated function
// (cmakeplus/graph/shared_functions.hpp).
#pragma once

#include <cmakeplus/graph/graph.hpp>
#include <cmakeplus/graph/shared_functions.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::exec {

// What an ELF object defines and uses, as a graph: functions that come and go
// with their users, and node 0 for everything that is always there.
struct ObjectCode {
    struct Node {
        std::string name;                    // of the COMDAT group; empty for file-local code
        std::vector<std::string> functions;  // weak functions in it: what another object can define instead
        std::vector<std::uint32_t> uses;     // sorted
        std::uint64_t size = 0;
        bool shareable = false;
    };
    std::vector<Node> nodes;
    bool initializers = false;  // code that runs before main
};
// nullopt: not a 64-bit little-endian ELF object.
[[nodiscard]] std::optional<ObjectCode> readObjectCode(std::string_view bytes);

// For objects that are linked together: the functions each one defines for the
// others. Every function that some object needs then has an owner that still
// emits it when all others leave it out.
[[nodiscard]] std::vector<std::vector<std::string>> chooseOwners(const std::vector<ObjectCode>& objects, bool archived);

// The owners for a graph whose objects were compiled without sharing.
[[nodiscard]] graph::FunctionsByObject shareFunctions(const graph::Graph& g);

// After a build with sharing: adds to `shared.kept` what objects written since
// `sinceNs` no longer define for the others, for each object that uses it.
// True when something was added, so the build has to go on.
[[nodiscard]] bool repairSharedFunctions(const graph::Graph& g, model::SharedFunctions& shared, std::int64_t sinceNs);

}  // namespace cmakeplus::exec
