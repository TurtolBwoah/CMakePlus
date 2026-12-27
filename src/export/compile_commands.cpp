#include <cmakeplus/export/export.hpp>

#include <cmakeplus/platform/fs.hpp>

#include <format>

namespace cmakeplus::exporter {

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                    out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
                else
                    out += c;
        }
    }
    return out;
}

std::string compileCommandsJson(const graph::Graph& g) {
    std::string o = "[";
    bool first = true;
    auto entry = [&](const graph::Action& a, const std::string& file, const std::string& replaces) {
        o += first ? "\n" : ",\n";
        first = false;
        o += "  {\n";
        o += std::format("    \"directory\": \"{}\",\n", jsonEscape(g.meta().root));
        o += std::format("    \"file\": \"{}\",\n", jsonEscape(file));
        o += "    \"arguments\": [";
        for (std::size_t i = 0; i < a.argv.size(); ++i) {
            // Tools built on an older Clang (clangd, clang-tidy) reject some values.
            if (i + 1 < a.argv.size() && ((a.argv[i] == "-Xclang" && a.argv[i + 1].starts_with("-gsrc-hash=")) ||
                                          (a.argv[i] == "-mllvm" && (a.argv[i + 1].starts_with("-cmakeplus-") || a.argv[i + 1].starts_with("-pgo-cold-func-opt="))))) {
                ++i;
                continue;
            }
            if (a.argv[i].starts_with("-fpass-plugin=")) continue;
            if (i) o += ", ";
            o += "\"" + jsonEscape(a.argv[i] == replaces ? file : a.argv[i]) + "\"";
        }
        o += "],\n";
        o += std::format("    \"output\": \"{}\"\n", jsonEscape(g.artifact(a.outputs.front()).path));
        o += "  }";
    };
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile || a.inputs.empty() || a.outputs.empty()) continue;
        const std::string& source = g.artifact(a.inputs.front()).path;
        if (!a.unity) {
            entry(a, source, {});
            continue;
        }
        // A unity chunk: one entry per member source, compiled as itself, so
        // editors (clangd) see the files people edit (Doc 8 §8.7).
        for (auto id : a.implicitInputs)
            if (g.artifact(id).kind == graph::ArtifactKind::Source) entry(a, g.artifact(id).path, source);
    }
    o += first ? "]\n" : "\n]\n";
    return o;
}

diag::Result<void> writeCompileCommands(const graph::Graph& g) {
    const std::string text = compileCommandsJson(g);
    const auto perConfig = platform::fromUtf8(g.meta().buildDir) / "compile_commands.json";
    if (auto r = platform::writeIfChanged(perConfig, text); !r) return std::unexpected(r.error());
    const auto atRoot = platform::fromUtf8(g.meta().root) / "compile_commands.json";
    if (auto r = platform::writeIfChanged(atRoot, text); !r) return std::unexpected(r.error());
    return {};
}

}  // namespace cmakeplus::exporter
