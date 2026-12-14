#include <cmakeplus/diag/render.hpp>

#include <format>

namespace cmakeplus::diag {

const std::string* SourceMap::find(std::string_view file) const {
    auto it = files_.find(file);
    return it == files_.end() ? nullptr : &it->second;
}

std::string_view severityName(Severity s) noexcept {
    switch (s) {
        case Severity::Error: return "error";
        case Severity::Warning: return "warning";
        case Severity::Note: return "note";
    }
    return "error";
}

namespace {

std::string_view lineOf(const std::string& text, std::uint32_t line) {
    std::size_t pos = 0;
    for (std::uint32_t l = 1; l < line; ++l) {
        pos = text.find('\n', pos);
        if (pos == std::string::npos) return {};
        ++pos;
    }
    std::size_t end = text.find('\n', pos);
    if (end == std::string::npos) end = text.size();
    std::string_view v(text.data() + pos, end - pos);
    if (!v.empty() && v.back() == '\r') v.remove_suffix(1);
    return v;
}

const char* colorOf(Severity s) {
    switch (s) {
        case Severity::Error: return "\x1b[1;31m";
        case Severity::Warning: return "\x1b[1;33m";
        case Severity::Note: return "\x1b[1;36m";
    }
    return "";
}

}  // namespace

std::string render(const Error& e, const SourceMap* sources, const RenderOptions& opts) {
    const char* bold = opts.color ? "\x1b[1m" : "";
    const char* blue = opts.color ? "\x1b[1;34m" : "";
    const char* reset = opts.color ? "\x1b[0m" : "";
    const char* sev = opts.color ? colorOf(e.severity) : "";

    std::string out;
    out += sev;
    out += severityName(e.severity);
    if (!e.code.empty()) out += std::format("[{}]", e.code);
    out += reset;
    out += std::format("{}: {}{}\n", bold, e.message, reset);

    std::string gutter = "  ";
    if (e.loc && e.loc->valid()) {
        const auto& loc = *e.loc;
        const std::string lineNo = std::to_string(loc.line);
        gutter = std::string(lineNo.size() + 1, ' ');
        out += std::format("{}{}-->{} {}:{}:{}\n", gutter.substr(1), blue, reset, loc.file,
                           loc.line, loc.col);
        const std::string* text = sources ? sources->find(loc.file) : nullptr;
        if (text) {
            std::string_view src = lineOf(*text, loc.line);
            out += std::format("{}{}|{}\n", gutter, blue, reset);
            out += std::format("{}{} |{} {}\n", blue, lineNo, reset, src);
            const std::uint32_t col = loc.col == 0 ? 1 : loc.col;
            std::string pad;
            // Preserve tabs so the caret lines up with the source line.
            for (std::uint32_t i = 1; i < col && i - 1 < src.size(); ++i)
                pad += src[i - 1] == '\t' ? '\t' : ' ';
            const std::uint32_t len = loc.length == 0 ? 1 : loc.length;
            out += std::format("{}{}|{} {}{}{}{}", gutter, blue, reset, pad, sev,
                               std::string(len, '^'), reset);
            if (!e.label.empty()) out += " " + e.label;
            out += "\n";
        }
    }
    for (const auto& n : e.notes) out += std::format("{}{}={} note: {}\n", gutter, blue, reset, n);
    for (const auto& h : e.help) out += std::format("{}{}={} help: {}\n", gutter, blue, reset, h);
    return out;
}

}  // namespace cmakeplus::diag
