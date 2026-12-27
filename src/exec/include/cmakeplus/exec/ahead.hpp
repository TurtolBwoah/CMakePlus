// Compiling the unsaved text of an editor (`cmakeplus ahead`): the object waits in
// out/<cfg>/ahead until a build finds that text saved, and then takes the place of the compile.
#pragma once

#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/graph/graph.hpp>

#include <string>
#include <string_view>

namespace cmakeplus::exec {

// Compiles `text` as the content of `source` (absolute) for every target that
// has it, exactly as a build would after saving it. Returns how many compiled:
// 0 for text with errors, and for compilers that cannot read a source from elsewhere.
[[nodiscard]] Result<std::size_t> compileAhead(const graph::Graph& g, const Tools& tools, const std::string& source,
                                               std::string_view text);

// Whether anything waits for restoreFromCache(), which puts it in place.
[[nodiscard]] bool compiledAhead(const graph::Graph& g);

}  // namespace cmakeplus::exec
