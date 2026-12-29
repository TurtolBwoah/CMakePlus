// C++20 modules: which module a source declares and which it imports.
//
// Windhover reads this from the sources while it plans, in-process, so there are
// no scan steps and the graph has its real edges from the start. An `import`
// or a module declaration has to stand on a line of its own and may not come
// from a macro (C++20 [cpp.pre], [cpp.module]), so no preprocessor is needed.
// `#if` is not evaluated: the imports of every branch count, which can only
// add edges. A missed import fails to compile, since compilers are given
// the modules they may read by name; it never builds with an old one.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::model {

struct ProjectModel;

struct ModuleUnit {
    enum class Kind { None, Interface, InternalPartition, Implementation } kind = Kind::None;
    std::string name;                  // "app.core" or "app.core:part"; empty for None
    std::vector<std::string> imports;  // full names, sorted; an implementation unit imports its interface
    // Whether other sources can import it (it has a BMI).
    [[nodiscard]] bool importable() const { return kind == Kind::Interface || kind == Kind::InternalPartition; }
    [[nodiscard]] std::string text() const;  // two units with the same text plan the same
};

[[nodiscard]] ModuleUnit scanModuleUnit(std::string_view source);

// .cppm, .ixx and the like.
[[nodiscard]] bool isModuleFile(std::string_view path);

// Sets SourceFile::module and ProjectModel::moduleScans for the targets that have
// module files or depend on one that has. Sources that take part in modules are
// compiled without precompiled headers and outside unity chunks.
void findModules(ProjectModel& pm);

}  // namespace windhover::model
