// `function_edits`: after an edit inside functions, only they are compiled, and
// put into the object that is there (docs/design/adr-012-function-edits.md).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace windhover::exec {

// Symbols of functions that cannot throw; true: with callers in the same object, which have no handlers.
using QuietFunctions = std::map<std::string, bool, std::less<>>;

// What the compiler wrote down about a source (tools/clang-fork/edit).
struct SourceFunctions {
    struct Function {
        std::size_t name = 0, body = 0, end = 0;  // offsets in the source
        bool editable = false;
    };
    std::vector<Function> functions;
    std::vector<std::size_t> lines, counters;  // what depends on __LINE__ and __COUNTER__
    std::vector<std::string> watched;          // clang warns when nothing uses these any more
    QuietFunctions quiet;
};
[[nodiscard]] std::optional<SourceFunctions> readSourceFunctions(std::string_view record);

struct FunctionEdit {
    std::vector<std::pair<std::size_t, std::size_t>> functions;  // the changed ones in the new text: from their name to their end
    std::vector<std::uint32_t> lines;                            // old line -> new line, 0: gone
    std::vector<std::pair<std::uint32_t, std::uint32_t>> old;    // the lines that they had, first and last
    std::vector<std::string> used;                               // what they use for the first time and clang might have warned about
    std::size_t size = 0;                                        // of the changed functions, in bytes
};
// nullopt: something other than the bodies of editable functions changed.
[[nodiscard]] std::optional<FunctionEdit> findFunctionEdit(std::string_view before, std::string_view after, const SourceFunctions& known);

// The compiler's warnings about `source` with its lines moved. nullopt: one is about a line that changed.
[[nodiscard]] std::optional<std::string> moveMessages(std::string_view output, std::string_view source, const FunctionEdit& edit);

// The object with the changed functions taken from `patch`: the code that was
// there jumps to theirs. `names`: what the compiler wrote about the patch.
[[nodiscard]] std::optional<std::string> patchObject(std::string object, std::string patch, std::string_view names, const QuietFunctions& quiet);

// `wind __edit --plugin <file> --out <object> [--dwo <file>] --in <source> -- <compile command>`
[[nodiscard]] int runEditStep(const std::vector<std::string>& args);

}  // namespace windhover::exec
