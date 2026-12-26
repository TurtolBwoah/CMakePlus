#include <cmakeplus/model/modules.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>

namespace cmakeplus::model {

namespace {

bool isWordChar(char c) {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_' || u >= 0x80;
}

// The source with comments and literals blanked and spliced lines joined.
std::string bareCode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    // Length of a line splice at k, or 0.
    const auto splice = [&](std::size_t k) -> std::size_t {
        if (k >= s.size() || s[k] != '\\') return 0;
        std::size_t e = k + 1;
        while (e < s.size() && (s[e] == ' ' || s[e] == '\t' || s[e] == '\r')) ++e;
        return e < s.size() && s[e] == '\n' ? e + 1 - k : 0;
    };
    while (i < s.size()) {
        if (const auto n = splice(i)) {
            i += n;
        } else if (s.substr(i).starts_with("//")) {
            while (i < s.size() && s[i] != '\n') i += std::max<std::size_t>(1, splice(i));
        } else if (s.substr(i).starts_with("/*")) {
            const auto end = s.find("*/", i + 2);
            i = end == std::string_view::npos ? s.size() : end + 2;
            out += ' ';  // also when it spans lines: the directive goes on after it
        } else if (s[i] == '"' && i > 0 && s[i - 1] == 'R' && s.find('(', i) != std::string_view::npos) {
            const auto open = s.find('(', i);
            const std::string close = ")" + std::string(s.substr(i + 1, open - i - 1)) + "\"";
            const auto end = s.find(close, open);
            i = end == std::string_view::npos ? s.size() : end + close.size();
            out += '"';
        } else if (s[i] == '"' || (s[i] == '\'' && !(i > 0 && isWordChar(s[i - 1]) && i + 1 < s.size() && isWordChar(s[i + 1])))) {
            const char quote = s[i++];  // not a digit separator: 1'000
            while (i < s.size() && s[i] != quote && s[i] != '\n') i += s[i] == '\\' ? 2 : 1;
            if (i < s.size() && s[i] == quote) ++i;
            out += '"';
        } else {
            out += s[i++];
        }
    }
    return out;
}

struct Line {
    std::string_view rest;
    void space() {
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '\r' || rest.front() == '\f' || rest.front() == '\v'))
            rest.remove_prefix(1);
    }
    std::string_view word() {
        space();
        std::size_t n = 0;
        while (n < rest.size() && isWordChar(rest[n])) ++n;
        const auto w = rest.substr(0, n);
        rest.remove_prefix(n);
        return w;
    }
    bool eat(char c) {
        space();
        if (!rest.starts_with(c)) return false;
        rest.remove_prefix(1);
        return true;
    }
    // "a.b.c", or "" when there is none.
    std::string dotted() {
        std::string name(word());
        while (!name.empty() && eat('.')) name += "." + std::string(word());
        return name;
    }
};

}  // namespace

std::string ModuleUnit::text() const {
    std::string t = std::to_string(static_cast<int>(kind)) + " " + name;
    for (const auto& i : imports) t += " " + i;
    return t;
}

ModuleUnit scanModuleUnit(std::string_view source) {
    ModuleUnit u;
    if (source.find("import") == std::string_view::npos && source.find("module") == std::string_view::npos) return u;
    const std::string code = bareCode(source);
    std::vector<std::string> partitions;  // ":p", of the module declared here
    for (std::size_t pos = 0; pos < code.size();) {
        const auto nl = std::min(code.find('\n', pos), code.size());
        Line line{std::string_view(code).substr(pos, nl - pos)};
        pos = nl + 1;
        while (true) {
            auto w = line.word();
            const bool exported = w == "export";
            if (exported) w = line.word();
            if (w != "module" && w != "import") break;
            std::string name = line.dotted();
            std::string part;
            if (line.eat(':')) part = line.dotted();
            line.space();
            // `module;`, `module :private;`, `import <header>;`, or `import` as an ordinary name.
            const bool declares = !name.empty() && (line.rest.starts_with(';') || line.rest.starts_with('['));
            if (w == "module") {
                if (declares && u.kind == ModuleUnit::Kind::None) {
                    u.name = part.empty() ? name : name + ":" + part;
                    u.kind = exported         ? ModuleUnit::Kind::Interface
                             : part.empty()   ? ModuleUnit::Kind::Implementation
                                              : ModuleUnit::Kind::InternalPartition;
                }
            } else if (declares) {
                u.imports.push_back(std::move(name));
            } else if (name.empty() && !part.empty()) {
                partitions.push_back(":" + part);
            }
            // Some compilers accept a second one on the same line.
            const auto semi = line.rest.find(';');
            if (semi == std::string_view::npos) break;
            line.rest.remove_prefix(semi + 1);
        }
    }
    const std::string primary = u.name.substr(0, u.name.find(':'));
    if (!primary.empty())
        for (const auto& p : partitions) u.imports.push_back(primary + p);
    if (u.kind == ModuleUnit::Kind::Implementation) u.imports.push_back(u.name);
    std::ranges::sort(u.imports);
    const auto dup = std::ranges::unique(u.imports);
    u.imports.erase(dup.begin(), dup.end());
    return u;
}

bool isModuleFile(std::string_view path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string_view::npos) return false;
    const std::string ext = fp::asciiLower(path.substr(dot));
    return ext == ".cppm" || ext == ".ixx" || ext == ".ccm" || ext == ".cxxm" || ext == ".c++m" || ext == ".mpp" || ext == ".mxx";
}

void findModules(ProjectModel& pm) {
    std::vector<bool> takesPart(pm.targets.size(), false);
    std::vector<SourceFile*> sources;
    for (auto& t : pm.targets) {  // dependencies come first
        bool on = std::ranges::any_of(t.sources, [](const SourceFile& s) { return isModuleFile(s.path); });
        for (const auto d : t.directDeps) on = on || takesPart[d.v];
        takesPart[t.id.v] = on;
        if (!on) continue;
        for (auto& s : t.sources)
            // shortcut: a generated source is not there yet when the first build is planned; scan it
            // in a step of its own (Ninja dyndep) when projects generate sources that use modules.
            if (s.language == toolchain::Language::Cxx && !s.path.starts_with(t.genDir + "/")) sources.push_back(&s);
    }
    std::vector<ModuleUnit> units(sources.size());
    platform::forEachRange(sources.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            if (const auto text = platform::readFile(platform::fromUtf8(sources[i]->path))) units[i] = scanModuleUnit(*text);
    }, 16);
    for (std::size_t i = 0; i < sources.size(); ++i) {
        SourceFile& s = *sources[i];
        pm.moduleScans.emplace_back(s.path, units[i].text());
        if (units[i].kind == ModuleUnit::Kind::None && units[i].imports.empty() && !isModuleFile(s.path)) continue;
        s.module = std::move(units[i]);
        s.pchExcluded = true;    // nothing may come before `module;`, and GCC has no PCHs with modules
        s.unityExcluded = true;  // a module unit is a translation unit of its own
    }
    std::ranges::sort(pm.moduleScans);
    const auto dup = std::ranges::unique(pm.moduleScans);
    pm.moduleScans.erase(dup.begin(), dup.end());
}

}  // namespace cmakeplus::model
