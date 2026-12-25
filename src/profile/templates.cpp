// Explicit template instantiations (Doc 19 P9): which instantiations of a
// traced build `extern template` can share, and the text edits for it.
#include <cmakeplus/profile/profile.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <unordered_map>

namespace cmakeplus::profile {

namespace {

constexpr auto npos = std::string_view::npos;

bool isWord(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// "A<x>::B<y>::f<z>" -> "A::B::f".
std::string withoutArgs(std::string_view name) {
    std::string out;
    int depth = 0;
    for (char c : name) {
        if (c == '>') --depth;
        else if (c == '<') ++depth;
        else if (depth == 0) out += c;
    }
    return out;
}

// The class template specialization a non-template member belongs to:
// "A<x>::B::f" -> "A<x>"; "" for function templates ("f<x>", "A<x>::f<y>")
// and for functions outside class templates.
std::string_view classOf(std::string_view name) {
    // operator<, operator-> and the like would upset the bracket count.
    int depth = 0;
    std::size_t end = name.size();
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (depth == 0 && name.substr(i).starts_with("::operator")) {
            end = i;
            const auto op = name.substr(i + 10);
            if (op.ends_with('>') && op != ">" && op != ">>" && op != "->" && op != "<=>") return {};  // operator=<x>
            break;
        }
        if (name[i] == '<') ++depth;
        else if (name[i] == '>') --depth;
    }
    const auto close = name.substr(0, end).rfind('>');
    if (close == npos || close + 1 == name.size()) return {};
    return name.substr(0, close + 1);
}

// Can another file of the project (and another standard library) spell and
// instantiate this? The compiler has the last word (cmdTemplates probes it).
bool spellable(std::string_view text) {
    for (std::string_view bad : {"(anonymous", "(lambda", "{lambda", "(unnamed", "{unnamed", "$", "decltype", "[clone", "'"})
        if (text.find(bad) != npos) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (!isWord(text[i]) || (i && isWord(text[i - 1]))) continue;
        std::size_t e = i;
        while (e < text.size() && isWord(text[e])) ++e;
        const auto id = text.substr(i, e - i);
        // Reserved names are the standard library's internals.
        if (id.find("__") != npos || (id.size() > 1 && id[0] == '_' && std::isupper(static_cast<unsigned char>(id[1])))) return false;
    }
    return true;
}

// Does the text name a type from outside std? [namespace.std]: only then may
// a program explicitly instantiate a std class template.
bool namesProjectType(std::string_view text) {
    static constexpr std::array<std::string_view, 21> kBuiltin{
        "bool", "char", "char8_t", "char16_t", "char32_t", "wchar_t", "short", "int", "long", "signed", "unsigned",
        "float", "double", "void", "const", "volatile", "true", "false", "nullptr_t", "nullptr", "noexcept"};
    for (std::size_t i = 0; i < text.size();) {
        if (!isWord(text[i])) {
            ++i;
            continue;
        }
        std::size_t e = i;
        while (e < text.size() && (isWord(text[e]) || text[e] == ':')) ++e;
        const auto id = text.substr(i, e - i);
        // "::iterator" after a '>' belongs to what came before it.
        const bool member = i && text[i - 1] == ':';
        if (!member && !id.starts_with("std::") && !std::isdigit(static_cast<unsigned char>(id[0])) &&
            std::ranges::find(kBuiltin, id) == kBuiltin.end())
            return true;
        i = e;
    }
    return false;
}

void replaceAll(std::string& s, std::string_view from, std::string_view to) {
    for (std::size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
}

// A demangled signature as a person would write it, so that it also compiles
// with other standard libraries: no inline namespaces, ABI tags or default
// arguments of std templates.
std::string portable(std::string s) {
    replaceAll(s, "std::__cxx11::", "std::");
    replaceAll(s, "std::__1::", "std::");
    for (std::size_t at; (at = s.find("[abi:")) != std::string::npos;) {
        const auto end = s.find(']', at);
        s.erase(at, end == std::string::npos ? end : end - at + 1);
    }
    constexpr std::string_view alloc = ", std::allocator<";
    for (std::size_t at = 0; (at = s.find(alloc, at)) != std::string::npos;) {
        std::size_t e = at + alloc.size();
        for (int depth = 1; e < s.size() && depth; ++e) depth += s[e] == '<' ? 1 : s[e] == '>' ? -1 : 0;
        const auto next = s.find_first_not_of(' ', e);
        if (next != std::string::npos && s[next] == '>') s.erase(at, next - at);
        else at = e;
    }
    for (std::string_view sp : {"", " "}) {
        replaceAll(s, std::string("std::basic_string<char, std::char_traits<char>") + std::string(sp) + ">", "std::string");
        replaceAll(s, std::string("std::basic_string_view<char, std::char_traits<char>") + std::string(sp) + ">", "std::string_view");
    }
    return s;
}

// "int ns::f<A>(A const&)" -> "ns::f"; "" when it is not a function template
// specialization with a return type.
std::string familyOf(std::string_view signature) {
    int depth = 0;
    std::size_t begin = 0, end = npos;
    for (std::size_t i = 0; i < signature.size(); ++i) {
        const char c = signature[i];
        if (c == '<') ++depth;
        else if (c == '>') --depth;
        else if (depth == 0 && c == ' ') begin = i + 1;
        else if (depth == 0 && c == '(') {
            end = i;
            break;
        }
    }
    if (begin == 0 || end == npos || end <= begin || signature[end - 1] != '>') return {};
    const auto name = signature.substr(begin, end - begin);
    if (name.find("operator") != npos) return {};
    const auto star = name.find_first_not_of("*&");  // "A* ns::f<..>" keeps the star with the type
    return star == npos ? std::string() : withoutArgs(name.substr(star));
}

std::vector<std::string_view> linesOf(std::string_view text) {
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        out.push_back(text.substr(0, nl == npos ? npos : nl + 1));
        if (nl == npos) break;
        text.remove_prefix(nl + 1);
    }
    return out;
}

}  // namespace

std::string squeeze(std::string_view text) {
    std::string out;
    for (char c : text)
        if (!std::isspace(static_cast<unsigned char>(c))) out += c;
    return out;
}

std::vector<TemplateUse> templateUses(const std::map<std::uint32_t, CompileTrace>& traces,
                                      const std::map<std::uint32_t, std::vector<std::string>>& symbols) {
    std::map<std::string, TemplateUse> by;
    std::unordered_map<std::string, bool> classOk;
    for (const auto& [action, t] : traces) {
        std::map<std::string, std::set<std::string>> families;  // "ns::f" -> its signatures in this object
        if (const auto it = symbols.find(action); it != symbols.end())
            for (const auto& raw : it->second) {
                std::string sig = portable(raw);
                std::string family = familyOf(sig);
                if (family.empty() || family.starts_with("std::") || !spellable(sig)) continue;
                families[std::move(family)].insert(std::move(sig));
            }
        // An instantiation inside a counted one is part of its time.
        std::vector<bool> counted(t.functions.size());
        for (std::size_t i = 0; i < t.functions.size(); ++i) {
            const auto& f = t.functions[i];
            if (f.parent >= 0 && counted[static_cast<std::size_t>(f.parent)]) {
                counted[i] = true;
                continue;
            }
            auto add = [&](const std::string& decl, std::uint64_t us) {
                auto& u = by[decl];
                u.decl = decl;
                u.us[action] += us;
                counted[i] = true;
            };
            if (const auto cls = classOf(f.name); !cls.empty()) {
                const std::string decl = "class " + std::string(cls);
                auto [ok, fresh] = classOk.try_emplace(decl);
                if (fresh) ok->second = spellable(cls) && (!cls.starts_with("std::") || namesProjectType(cls));
                if (ok->second) add(decl, f.us);
            } else if (f.name.ends_with('>')) {
                if (const auto fam = families.find(withoutArgs(f.name)); fam != families.end())
                    // The trace does not say which signature this was: share the time.
                    for (const auto& sig : fam->second) add(sig, f.us / fam->second.size());
            }
        }
    }
    std::vector<std::pair<std::uint64_t, TemplateUse>> ranked;
    for (auto& [_, u] : by) {
        std::uint64_t sum = 0;
        for (const auto& [a, us] : u.us) sum += us;
        ranked.emplace_back(sum, std::move(u));
    }
    std::ranges::stable_sort(ranked, [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<TemplateUse> out;
    for (auto& [_, u] : ranked) out.push_back(std::move(u));
    return out;
}

std::vector<std::string> externTemplates(std::string_view header) {
    std::vector<std::string> out;
    for (std::size_t at = 0; (at = header.find("extern template ", at)) != npos;) {
        const auto end = header.find(';', at);
        if (end == npos) break;
        out.push_back(squeeze(header.substr(at + 7, end - at - 7)));
        at = end;
    }
    return out;
}

std::optional<std::string> addToHeader(std::string_view header, std::string_view marker, std::string_view block) {
    const auto lines = linesOf(header);
    std::vector<std::string> directives;  // squeezed: "#ifndefX"
    bool once = false;
    std::size_t last = npos;  // the last line with code on it
    std::size_t marked = npos;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string sq = squeeze(lines[i]);
        if (sq == squeeze(marker)) marked = i;
        if (sq.starts_with('#')) directives.push_back(sq);
        once |= sq.starts_with("#pragmaonce");
        if (!sq.empty() && !sq.starts_with("//")) last = i;
    }
    const bool guard = directives.size() >= 3 && directives[0].starts_with("#ifndef") && directives[1].starts_with("#define") &&
                       directives[1].substr(7).starts_with(directives[0].substr(7)) && squeeze(lines[last]).starts_with("#endif");
    if (marked == npos && !once && !guard) return std::nullopt;
    const std::size_t at = marked != npos ? marked + 1 : once ? lines.size() : last;

    const std::string_view eol = header.find("\r\n") == npos ? "\n" : "\r\n";
    std::string added = marked != npos ? std::string() : std::string("\n") + std::string(marker) + "\n";
    added += block;
    if (marked == npos && at < lines.size()) added += '\n';
    std::string out;
    for (std::size_t i = 0; i < at; ++i) out += lines[i];
    if (!out.empty() && !out.ends_with('\n')) out += eol;
    for (char c : added) {
        if (c == '\n') out += eol;
        else out += c;
    }
    for (std::size_t i = at; i < lines.size(); ++i) out += lines[i];
    return out;
}

std::optional<std::vector<std::size_t>> probeErrorLines(std::string_view output, std::string_view file) {
    std::set<std::size_t> all, block;
    bool inError = false;
    auto close = [&] {  // false: the error is not about one of the lines
        if (!inError) return true;
        // Clang prints where an instantiation comes from only once: a bare
        // error continues the one before.
        if (block.empty()) return !all.empty();
        if (block.contains(1)) return false;
        all.insert(block.begin(), block.end());
        return true;
    };
    for (const auto line : linesOf(output)) {
        if (line.starts_with("In file included from")) continue;
        if (line.find(" error: ") != npos || line.find("fatal error") != npos) {
            if (!close()) return std::nullopt;
            inError = true;
            block.clear();
        }
        for (std::size_t at = 0; (at = line.find(file, at)) != npos;) {
            at += file.size();
            if (at >= line.size() || (line[at] != ':' && line[at] != '(')) continue;
            std::size_t n = 0;
            while (++at < line.size() && std::isdigit(static_cast<unsigned char>(line[at])) && n < 1'000'000)
                n = n * 10 + static_cast<std::size_t>(line[at] - '0');
            if (n) block.insert(n);
        }
    }
    if (!close()) return std::nullopt;
    return std::vector<std::size_t>(all.begin(), all.end());
}

}  // namespace cmakeplus::profile
