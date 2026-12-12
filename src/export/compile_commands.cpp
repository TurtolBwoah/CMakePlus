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
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile || a.inputs.empty() || a.outputs.empty()) continue;
        o += first ? "\n" : ",\n";
        first = false;
        o += "  {\n";
        o += std::format("    \"directory\": \"{}\",\n", jsonEscape(g.meta().root));
        o += std::format("    \"file\": \"{}\",\n", jsonEscape(g.artifact(a.inputs.front()).path));
        o += "    \"arguments\": [";
        for (std::size_t i = 0; i < a.argv.size(); ++i) {
            if (i) o += ", ";
            o += "\"" + jsonEscape(a.argv[i]) + "\"";
        }
        o += "],\n";
        o += std::format("    \"output\": \"{}\"\n", jsonEscape(g.artifact(a.outputs.front()).path));
        o += "  }";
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
