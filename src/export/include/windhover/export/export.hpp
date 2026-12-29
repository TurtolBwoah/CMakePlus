// IDE and tooling exports (Doc 4 §4.C.6).
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/graph/graph.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace windhover::exporter {

// compile_commands.json text for every compile action (clangd, VS Code).
[[nodiscard]] std::string compileCommandsJson(const graph::Graph& g);

// Writes out/<cfg>/compile_commands.json and a copy at the project root
// (the active config), both atomically and only when changed.
[[nodiscard]] diag::Result<void> writeCompileCommands(const graph::Graph& g);

// Visual Studio "Open Folder" files: .vs/tasks.vs.json (Build, Rebuild, Clean
// through windhover), .vs/launch.vs.json (F5 on every program and test) and
// CppProperties.json (IntelliSense). One entry set per configuration; the
// first configuration is the one VS's Build command uses.
struct VisualStudioFiles {
    std::string tasks, launch, cppProperties;
};
[[nodiscard]] VisualStudioFiles visualStudioFiles(const std::vector<const graph::Graph*>& configs,
                                                  std::string_view windExe);

// Graphviz DOT of the target dependency graph.
[[nodiscard]] std::string targetGraphDot(const graph::Graph& g);

// JSON string escaping (RFC 8259).
[[nodiscard]] std::string jsonEscape(std::string_view s);

}  // namespace windhover::exporter
