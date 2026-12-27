// Component builds on Windows (Doc 19 P8): a DLL exports only what it is told
// to, so the symbols of a static library built as a DLL are read from its
// object files and written to a module-definition (.def) file.
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/graph/graph.hpp>

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::exec {

using diag::Result;

// The external symbols of a COFF object (regular or /bigobj).
struct CoffSymbols {
    std::set<std::string> functions;  // defined here only
    // Templates: any object may hold a copy. Exported too, because a user may
    // rely on `extern template`. Other inline functions are left out: each
    // user compiles its own copy.
    std::set<std::string> templates;
    std::set<std::string> data;       // variables; users cannot link them without __declspec(dllimport)
    std::set<std::string> exported;   // already exported with __declspec(dllexport)
    std::set<std::string> undefined;
};

// E4102 if `object` is not a COFF object (e.g. LTO code).
[[nodiscard]] Result<CoffSymbols> readCoffSymbols(std::string_view object);

// `cmakeplus __export-symbols <list> <def>`: writes the .def file for the
// objects named in `list` (one path per line), only when it changed.
[[nodiscard]] Result<void> writeExportDefinitions(const std::string& list, const std::string& def);

struct SharedVariable {
    std::string user, owner;  // target names
    std::string symbol;       // decorated
};
// After a failed component build: variables of one library that another
// target's objects use directly, which the linker reports as unresolved.
[[nodiscard]] std::vector<SharedVariable> variablesUsedAcrossLibraries(const graph::Graph& g);

// link_mode = "auto" on Linux, after a build: whether the loader finds every
// symbol that the libraries need. A static library may use one that the program
// defines but does not export, and linkers seldom tell when it is a shared one.
// On Windows linkers tell, and this only notes that everything linked once.
// Looks only at programs in `outputs` (empty: all): those linked since the last
// check of every program, or all when a library needs a new symbol.
[[nodiscard]] bool programsFindSymbols(const graph::Graph& g, const std::vector<std::string>& outputs);

// After a program failed to link in that mode: whether static libraries may do better,
// since nothing linked yet or something new crosses a library's border.
[[nodiscard]] bool sharedLinksMayFail(const graph::Graph& g);

}  // namespace cmakeplus::exec
