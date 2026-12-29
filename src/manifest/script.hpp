// Private to the manifest module: running a windhover.build script.
#pragma once

#include <windhover/manifest/manifest.hpp>

#include <toml.hpp>

namespace windhover::manifest {

struct ScriptResult {
    // What the script built, as if it had been read from a windhover.toml.
    // Nodes carry the script's source positions; the `end` of a key's region
    // is {0, n} for the n-th key, because positions do not give the order in
    // a loop (Parser::ordered).
    toml::table root;
    std::string toml;  // `root` as text
    std::vector<ScriptOption> options;
};

// Runs `<dir>/windhover.build`. `display` names it in diagnostics and `base` is
// the parsed windhover.toml next to it (nullptr: none). Every file read
// as script goes to `files`.
[[nodiscard]] diag::Result<ScriptResult> runScript(const std::filesystem::path& dir, const std::string& display,
                                                   const toml::table* base, const ScriptInputs& inputs,
                                                   std::vector<LoadedFile>& files);

// The keys of the manifest root and of a target.
[[nodiscard]] const std::vector<std::string>& rootKeys();
[[nodiscard]] const std::vector<std::string>& targetKeys();

// The rest of parse(): validates a parsed manifest.
[[nodiscard]] std::optional<Manifest> parseTable(const toml::table& root, std::string displayPath, diag::Diagnostics& diags,
                                                 ParseOptions options);

}  // namespace windhover::manifest
