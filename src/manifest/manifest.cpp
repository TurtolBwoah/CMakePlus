#include <windhover/manifest/manifest.hpp>

#include <windhover/manifest/cfg.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <set>

#include <toml.hpp>

#include "script.hpp"

namespace windhover::manifest {

const std::vector<std::string>& rootKeys() {
    static const std::vector<std::string> kRootKeys{"format", "project", "configs", "defaults",
                                                    "toolchain", "target", "workspace", "tools", "platform",
                                                    "dependencies", "vcpkg", "cache"};
    return kRootKeys;
}

const std::vector<std::string>& targetKeys() {
    static const std::vector<std::string> kKeys{
        "type", "sources", "exclude", "deps", "public_deps", "output_name", "subsystem",
        "includes", "defines", "compile_options", "link_options", "link_libraries",
        "public", "private", "interface", "when", "test", "generate", "configure", "host_tool",
        "packages", "public_packages", "pch", "pch_reuse_from", "std_pch", "project_pch", "import_std",
        "unity_exclude"};
    return kKeys;
}

std::string nameOfFolder(const std::filesystem::path& dir) {
    std::filesystem::path full = std::filesystem::absolute(dir).lexically_normal();
    if (!full.has_filename()) full = full.parent_path();
    std::string name = fp::asciiLower(platform::toUtf8(full.filename()));
    for (char& c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) c = '-';
    return name.empty() ? "project" : name;
}

namespace {

template <class E>
struct EnumEntry {
    std::string_view name;
    E value;
};

constexpr std::array kTargetTypes{EnumEntry<TargetType>{"executable", TargetType::Executable},
                                  EnumEntry<TargetType>{"static", TargetType::Static},
                                  EnumEntry<TargetType>{"shared", TargetType::Shared},
                                  EnumEntry<TargetType>{"object", TargetType::Object},
                                  EnumEntry<TargetType>{"test", TargetType::Test}};
// Target types from the format-1 schema that are not implemented yet.
constexpr std::array<std::string_view, 1> kFutureTargetTypes{"interface"};

constexpr std::array kOptimize{EnumEntry<Optimize>{"none", Optimize::None},
                               EnumEntry<Optimize>{"size", Optimize::Size},
                               EnumEntry<Optimize>{"speed", Optimize::Speed},
                               EnumEntry<Optimize>{"max", Optimize::Max}};
constexpr std::array kDebugInfo{EnumEntry<DebugInfo>{"none", DebugInfo::None},
                                EnumEntry<DebugInfo>{"lines", DebugInfo::Lines},
                                EnumEntry<DebugInfo>{"embedded", DebugInfo::Embedded},
                                EnumEntry<DebugInfo>{"split", DebugInfo::Split}};
constexpr std::array<std::string_view, 2> kFutureDebugInfo{"separate", "edit-and-continue"};
constexpr std::array kRuntime{EnumEntry<Runtime>{"dynamic", Runtime::Dynamic},
                              EnumEntry<Runtime>{"dynamic-debug", Runtime::DynamicDebug},
                              EnumEntry<Runtime>{"static", Runtime::Static},
                              EnumEntry<Runtime>{"static-debug", Runtime::StaticDebug}};
constexpr std::array kWarnings{EnumEntry<Warnings>{"off", Warnings::Off},
                               EnumEntry<Warnings>{"default", Warnings::Default},
                               EnumEntry<Warnings>{"high", Warnings::High},
                               EnumEntry<Warnings>{"max", Warnings::Max}};
constexpr std::array kSubsystem{EnumEntry<Subsystem>{"console", Subsystem::Console},
                                EnumEntry<Subsystem>{"windows", Subsystem::Windows}};
constexpr std::array kCxxStd{EnumEntry<CxxStd>{"c++11", CxxStd::Cxx11},
                             EnumEntry<CxxStd>{"c++14", CxxStd::Cxx14},
                             EnumEntry<CxxStd>{"c++17", CxxStd::Cxx17},
                             EnumEntry<CxxStd>{"c++20", CxxStd::Cxx20},
                             EnumEntry<CxxStd>{"c++23", CxxStd::Cxx23},
                             EnumEntry<CxxStd>{"c++26", CxxStd::Cxx26}};
constexpr std::array kCStd{EnumEntry<CStd>{"c11", CStd::C11}, EnumEntry<CStd>{"c17", CStd::C17},
                           EnumEntry<CStd>{"c23", CStd::C23}};
constexpr std::array kDeterminism{EnumEntry<Determinism>{"off", Determinism::Off},
                                  EnumEntry<Determinism>{"strict", Determinism::Strict}};
constexpr std::array kLinkMode{EnumEntry<LinkMode>{"static", LinkMode::Static},
                               EnumEntry<LinkMode>{"component", LinkMode::Component},
                               EnumEntry<LinkMode>{"auto", LinkMode::Auto}};
constexpr std::array kCodegen{EnumEntry<Codegen>{"standard", Codegen::Standard}, EnumEntry<Codegen>{"fast", Codegen::Fast}};
constexpr std::array kLto{EnumEntry<Lto>{"off", Lto::Off}, EnumEntry<Lto>{"thin", Lto::Thin},
                          EnumEntry<Lto>{"full", Lto::Full}};

template <class E, std::size_t N>
std::string_view nameOf(const std::array<EnumEntry<E>, N>& table, E v) {
    for (const auto& e : table)
        if (e.value == v) return e.name;
    return "?";
}

// Keys of the format-1 schema (Doc 10 §10.3) that this version does not
// implement yet. They are recognized so that the user gets E0004 ("not
// implemented yet") instead of E0101 ("unknown key").
const std::set<std::string, std::less<>> kFutureRootKeys{"pools", "unstable"};
const std::set<std::string, std::less<>> kFutureTargetKeys{};
const std::set<std::string, std::less<>> kFutureConfigKeys{
    "iterator_debug_level", "link", "imported_config"};
const std::set<std::string, std::less<>> kFutureToolchainKeys{"msvc", "windows_sdk", "clang", "gcc",
                                                              "file", "env_passthrough"};

class Parser {
public:
    Parser(std::string path, diag::Diagnostics& diags, ParseOptions opts = {})
        : path_(std::move(path)), diags_(diags), opts_(opts) {}

    std::optional<Manifest> run(std::string_view text);
    std::optional<Manifest> run(const toml::table& root);

private:
    SourceLoc loc(const toml::source_region& r, std::size_t length = 0) const {
        SourceLoc l;
        l.file = r.path ? *r.path : path_;  // a script can include other files
        l.line = static_cast<std::uint32_t>(r.begin.line);
        l.col = static_cast<std::uint32_t>(r.begin.column);
        l.length = static_cast<std::uint32_t>(length);
        return l;
    }
    SourceLoc keyLoc(const toml::key& k) const { return loc(k.source(), k.str().size()); }
    SourceLoc nodeLoc(const toml::node& n) const {
        std::size_t len = 0;
        const auto& s = n.source();
        if (s.begin.line == s.end.line && s.end.column > s.begin.column)
            len = s.end.column - s.begin.column;
        return loc(s, len);
    }

    void error(std::string code, std::string msg, SourceLoc l, std::string help = {}) {
        diag::Error e = diag::makeError(std::move(code), std::move(msg));
        e.loc = std::move(l);
        if (!help.empty()) e.help.push_back(std::move(help));
        diags_.add(std::move(e));
    }

    static std::string_view typeName(const toml::node& n) {
        switch (n.type()) {
            case toml::node_type::table: return "table";
            case toml::node_type::array: return "array";
            case toml::node_type::string: return "string";
            case toml::node_type::integer: return "integer";
            case toml::node_type::floating_point: return "float";
            case toml::node_type::boolean: return "boolean";
            case toml::node_type::date: return "date";
            case toml::node_type::time: return "time";
            case toml::node_type::date_time: return "date-time";
            default: return "nothing";
        }
    }

    // Returns entries sorted by their position in the file (toml::table is
    // ordered by key, but declaration order matters for configs and targets).
    static std::vector<std::pair<const toml::key*, const toml::node*>> ordered(const toml::table& t) {
        std::vector<std::pair<const toml::key*, const toml::node*>> v;
        for (auto&& [k, n] : t) v.emplace_back(&k, &n);
        std::ranges::sort(v, [](const auto& a, const auto& b) {
            // The tables of a script carry their order in `end` (ScriptResult::root).
            const auto& ea = a.first->source().end;
            const auto& eb = b.first->source().end;
            if (ea.line == 0 && eb.line == 0) return ea.column < eb.column;
            const auto& sa = a.first->source().begin;
            const auto& sb = b.first->source().begin;
            if (sa.line != sb.line) return sa.line < sb.line;
            return sa.column < sb.column;
        });
        return v;
    }

    void unknownKey(const toml::key& k, std::string_view where, const std::vector<std::string>& known,
                    const std::set<std::string, std::less<>>& future) {
        if (future.contains(k.str())) {
            error("E0004",
                  std::format("'{}' in {} is part of the format but not implemented yet in this "
                              "version of windhover",
                              k.str(), where),
                  keyLoc(k));
            return;
        }
        if (k.str().starts_with("x-")) return;  // extension keys are ignored (Doc 10 §10.11)
        std::string help;
        if (auto s = diag::didYouMean(k.str(), known)) help = std::format("did you mean '{}'?", *s);
        error("E0101", std::format("unknown key '{}' in {}", k.str(), where), keyLoc(k), help);
    }

    std::optional<Located<std::string>> getString(const toml::key& k, const toml::node& n,
                                                  std::string_view where) {
        if (auto s = n.as_string()) return Located<std::string>{s->get(), nodeLoc(n)};
        error("E0102", std::format("{}.{} must be a string, found {}", where, k.str(), typeName(n)),
              nodeLoc(n));
        return std::nullopt;
    }

    std::optional<Located<std::int64_t>> getInt(const toml::key& k, const toml::node& n, std::string_view where) {
        if (auto i = n.as_integer()) return Located<std::int64_t>{i->get(), nodeLoc(n)};
        error("E0102", std::format("{}.{} must be an integer, found {}", where, k.str(), typeName(n)),
              nodeLoc(n));
        return std::nullopt;
    }

    std::optional<Located<bool>> getBool(const toml::key& k, const toml::node& n, std::string_view where) {
        if (auto b = n.as_boolean()) return Located<bool>{b->get(), nodeLoc(n)};
        error("E0102", std::format("{}.{} must be a boolean, found {}", where, k.str(), typeName(n)),
              nodeLoc(n));
        return std::nullopt;
    }

    bool getStringList(const toml::key& k, const toml::node& n, std::string_view where, StringList& out) {
        const auto* arr = n.as_array();
        if (!arr) {
            std::string help;
            if (n.is_string())
                help = std::format("{} = [\"{}\"]", k.str(), n.as_string()->get());
            error("E0102",
                  std::format("{}.{} must be an array of strings, found {}", where, k.str(), typeName(n)),
                  nodeLoc(n), help);
            return false;
        }
        bool ok = true;
        for (const auto& item : *arr) {
            if (auto s = item.as_string()) {
                out.push_back({s->get(), nodeLoc(item)});
            } else {
                error("E0102",
                      std::format("{}.{} must be an array of strings, found an element of type {}",
                                  where, k.str(), typeName(item)),
                      nodeLoc(item));
                ok = false;
            }
        }
        return ok;
    }

    template <class E, std::size_t N, std::size_t F = 0>
    std::optional<Located<E>> getEnum(const toml::key& k, const toml::node& n, std::string_view where,
                                      const std::array<EnumEntry<E>, N>& table,
                                      const std::array<std::string_view, F>* future = nullptr) {
        auto s = getString(k, n, where);
        if (!s) return std::nullopt;
        for (const auto& e : table)
            if (e.name == s->value) return Located<E>{e.value, s->loc};
        if (future && std::ranges::find(*future, s->value) != future->end()) {
            error("E0004",
                  std::format("{}.{} = \"{}\" is part of the format but not implemented yet in this "
                              "version of windhover",
                              where, k.str(), s->value),
                  s->loc);
            return std::nullopt;
        }
        std::string list;
        std::vector<std::string> names;
        for (const auto& e : table) {
            if (!list.empty()) list += ", ";
            list += e.name;
            names.emplace_back(e.name);
        }
        std::string help;
        if (auto d = diag::didYouMean(s->value, names)) help = std::format("did you mean \"{}\"?", *d);
        error("E0103",
              std::format("{}.{} = \"{}\"; expected one of: {}", where, k.str(), s->value, list),
              s->loc, help);
        return std::nullopt;
    }

    const toml::table* asTable(const toml::key& k, const toml::node& n, std::string_view where) {
        if (auto t = n.as_table()) return t;
        error("E0102", std::format("{}.{} must be a table, found {}", where, k.str(), typeName(n)),
              nodeLoc(n));
        return nullptr;
    }

    void parseProject(const toml::key& key, const toml::node& node, Manifest& m);
    void parseConfigs(const toml::key& key, const toml::node& node, Manifest& m);
    void parseDefaults(const toml::key& key, const toml::node& node, Manifest& m);
    void parseToolchain(const toml::key& key, const toml::node& node, Manifest& m);
    void parseTargets(const toml::key& key, const toml::node& node, Manifest& m);
    void parseTarget(const toml::key& key, const toml::table& t, Manifest& m);
    // Parses the keys of a target table, or of one [[when]] block (when != nullptr).
    bool parseTargetKeys(const toml::table& t, const std::string& where, Target& target, When* when);
    void parseWhens(const toml::key& key, const toml::node& node, const std::string& where, Target& target);
    void parseTestTable(const toml::key& key, const toml::node& node, const std::string& where, Target& target);
    bool parseUsageKey(std::string_view name, const toml::key& k, const toml::node& n, std::string_view where,
                       Usage& u);
    void parseUsageTable(const toml::key& key, const toml::node& node, std::string_view where, Usage& u,
                         When* when);
    void parseWorkspace(const toml::key& key, const toml::node& node, Manifest& m);
    void parseTools(const toml::key& key, const toml::node& node, Manifest& m);
    void parsePlatforms(const toml::key& key, const toml::node& node, Manifest& m);
    void parseGenerates(const toml::node& node, const std::string& where, Target& target);
    void parseConfigures(const toml::node& node, const std::string& where, Target& target);
    void parseDependencies(const toml::key& key, const toml::node& node, Manifest& m);
    void parseDependency(const toml::key& key, const toml::node& node, Dependency& d);
    std::optional<ManualUsage> parseUsage(const toml::key& key, const toml::node& node, const std::string& where,
                                          std::string_view base);
    void parseVcpkg(const toml::key& key, const toml::node& node, Manifest& m);
    void checkDefines(const StringList& defines, std::string_view where);
    void parseCache(const toml::key& key, const toml::node& node, Manifest& m);
    std::optional<UnitySettings> parseUnity(const toml::key& key, const toml::node& node, const std::string& where);

public:
    void validateReferences(const Manifest& m);
    void validateTargets(const Manifest& m);

private:
    std::string path_;
    diag::Diagnostics& diags_;
    ParseOptions opts_;
};

// Normalized relative path that stays inside its base, or "" if it is absolute or escapes.
std::string normalizeRel(std::string_view p) {
    std::string n;
    std::vector<std::string> parts;
    std::size_t start = 0;
    if (p.empty() || p.front() == '/' || p.front() == '\\' || (p.size() > 1 && p[1] == ':')) return {};
    while (start <= p.size()) {
        auto end = p.find_first_of("/\\", start);
        if (end == std::string_view::npos) end = p.size();
        const std::string_view seg = p.substr(start, end - start);
        if (seg == "..") {
            if (parts.empty()) return {};
            parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.emplace_back(seg);
        }
        start = end + 1;
    }
    for (const auto& s : parts) n += (n.empty() ? "" : "/") + s;
    return n;
}

bool isCIdentifier(std::string_view s) {
    return !s.empty() && !(s.front() >= '0' && s.front() <= '9') && std::ranges::all_of(s, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    });
}

bool validName(std::string_view s, bool allowUpper) {
    if (s.empty()) return false;
    return std::ranges::all_of(s, [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
               (allowUpper && c >= 'A' && c <= 'Z');
    });
}

std::optional<Manifest> Parser::run(std::string_view text) {
    toml::parse_result result = toml::parse(text, path_);
    if (!result) {
        const auto& err = result.error();
        SourceLoc l = loc(err.source());
        error("E0005", std::format("invalid TOML: {}", err.description()), l);
        return std::nullopt;
    }
    return run(result.table());
}

std::optional<Manifest> Parser::run(const toml::table& root) {
    Manifest m;
    m.path = path_;

    // format (required, Doc 10 §10.11)
    const toml::node* fmt = root.get("format");
    if (!fmt) {
        error("E0001", "missing required key 'format'", SourceLoc{path_, 1, 1, 0},
              "add `format = 1` as the first line");
    } else if (auto i = fmt->as_integer(); !i) {
        error("E0102", std::format("'format' must be an integer, found {}", typeName(*fmt)),
              nodeLoc(*fmt), "format = 1");
    } else if (i->get() < 1 || i->get() > kMaxFormat) {
        error("E0001",
              std::format("unsupported format = {} (this windhover supports 1..={})", i->get(),
                          kMaxFormat),
              nodeLoc(*fmt), "upgrade windhover, or set format = 1");
    } else {
        m.format = i->get();
    }

    bool haveProject = false;
    for (auto [kp, np] : ordered(root)) {
        const toml::key& k = *kp;
        const toml::node& n = *np;
        const std::string name(k.str());
        if (name == "format") continue;
        if (name == "project") {
            haveProject = true;
            parseProject(k, n, m);
        } else if (name == "configs") {
            parseConfigs(k, n, m);
        } else if (name == "defaults") {
            parseDefaults(k, n, m);
        } else if (name == "toolchain") {
            parseToolchain(k, n, m);
        } else if (name == "target") {
            parseTargets(k, n, m);
        } else if (name == "workspace") {
            parseWorkspace(k, n, m);
        } else if (name == "tools") {
            parseTools(k, n, m);
        } else if (name == "platform") {
            parsePlatforms(k, n, m);
        } else if (name == "dependencies") {
            parseDependencies(k, n, m);
        } else if (name == "vcpkg") {
            parseVcpkg(k, n, m);
        } else if (name == "cache") {
            parseCache(k, n, m);
        } else {
            unknownKey(k, "the manifest root", rootKeys(), kFutureRootKeys);
        }
    }
    if (!haveProject)
        error("E0108", "missing required table [project]", SourceLoc{path_, 1, 1, 0},
              "add a [project] table with name = \"my-project\"");

    validateReferences(m);
    if (diags_.hasErrors()) return std::nullopt;
    return m;
}

void Parser::parseWorkspace(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"members", "default_members"};
    WorkspaceDecl w;
    w.loc = keyLoc(key);
    bool haveMembers = false;
    for (auto [kp, np] : ordered(*t)) {
        if (kp->str() == "members") {
            haveMembers = true;
            getStringList(*kp, *np, "[workspace]", w.members);
        } else if (kp->str() == "default_members") {
            getStringList(*kp, *np, "[workspace]", w.defaultMembers);
        } else {
            unknownKey(*kp, "[workspace]", kKeys, {});
        }
    }
    if (!haveMembers)
        error("E0108", "[workspace] is missing the required key 'members'", w.loc, "members = [\"libs/*\", \"app\"]");
    m.workspace = std::move(w);
}

void Parser::parseTools(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"find", "extra_inputs"};
    for (auto [kp, np] : ordered(*t)) {
        const std::string where = std::format("[tools.{}]", kp->str());
        const toml::table* tt = asTable(*kp, *np, "[tools]");
        if (!tt) continue;
        ToolDecl d;
        d.name = {std::string(kp->str()), keyLoc(*kp)};
        if (!validName(d.name.value, true))
            error("E0104", std::format("tool name '{}' is not valid; use letters, digits, '_' and '-'", d.name.value),
                  d.name.loc);
        for (auto [k2, n2] : ordered(*tt)) {
            if (k2->str() == "find") getStringList(*k2, *n2, where, d.find);
            else if (k2->str() == "extra_inputs") getStringList(*k2, *n2, where, d.extraInputs);
            else if (k2->str() == "version")
                error("E0004", std::format("'version' in {} is part of the format but not implemented yet in this "
                                           "version of windhover", where),
                      keyLoc(*k2));
            else unknownKey(*k2, where, kKeys, {});
        }
        if (d.find.empty())
            error("E0108", std::format("{} is missing the required key 'find'", where), d.name.loc,
                  "find = [\"python3\", \"python\"]");
        m.tools.push_back(std::move(d));
    }
}

void Parser::parsePlatforms(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"target", "cc", "cxx", "sysroot", "min_version", "flags", "link_options", "runner"};
    for (auto [kp, np] : ordered(*t)) {
        const std::string where = std::format("[platform.{}]", kp->str());
        const toml::table* tt = asTable(*kp, *np, "[platform]");
        if (!tt) continue;
        PlatformDecl d;
        d.name = {std::string(kp->str()), keyLoc(*kp)};
        if (!validName(d.name.value, true))
            error("E0104", std::format("platform name '{}' is not valid; use letters, digits, '_' and '-'", d.name.value), d.name.loc);
        for (auto [k2, n2] : ordered(*tt)) {
            if (k2->str() == "target") d.target = getString(*k2, *n2, where);
            else if (k2->str() == "cc") d.cc = getString(*k2, *n2, where);
            else if (k2->str() == "cxx") d.cxx = getString(*k2, *n2, where);
            else if (k2->str() == "sysroot") d.sysroot = getString(*k2, *n2, where);
            else if (k2->str() == "min_version") d.minVersion = getString(*k2, *n2, where);
            else if (k2->str() == "flags") getStringList(*k2, *n2, where, d.flags);
            else if (k2->str() == "link_options") getStringList(*k2, *n2, where, d.linkOptions);
            else if (k2->str() == "runner") getStringList(*k2, *n2, where, d.runner);
            else unknownKey(*k2, where, kKeys, {});
        }
        m.platforms.push_back(std::move(d));
    }
}

namespace {
bool validPortName(std::string_view s) {
    if (s.empty() || s.front() == '-' || s.back() == '-') return false;
    return std::ranges::all_of(s, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}
bool validFeatureName(std::string_view s) { return validPortName(s); }
bool isHex40(std::string_view s) {
    return s.size() == 40 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
}  // namespace

void Parser::parseDependencies(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    for (auto [kp, np] : ordered(*t)) {
        Dependency d;
        d.name = {std::string(kp->str()), keyLoc(*kp)};
        if (!validPortName(d.name.value))
            error("E0104",
                  std::format("'{}' is not a valid vcpkg port name; use lowercase letters, digits and '-'", d.name.value),
                  d.name.loc);
        parseDependency(*kp, *np, d);
        m.dependencies.push_back(std::move(d));
    }
}

void Parser::parseDependency(const toml::key& key, const toml::node& node, Dependency& d) {
    const std::string where = std::format("[dependencies.{}]", key.str());
    auto setVersion = [&](const Located<std::string>& v) {
        if (v.value == "*") return;
        const bool ok = !v.value.empty() && std::ranges::all_of(v.value, [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_' || c == '#';
        });
        if (!ok) {
            error("E0110",
                  std::format("{} version \"{}\" is not a version; write a vcpkg version such as \"1.14.1\", or \"*\"",
                              where, v.value),
                  v.loc, "the version is a minimum (vcpkg \"version>=\"); range syntax is not supported");
            return;
        }
        d.version = v;
    };
    if (auto s = node.as_string()) {
        setVersion({s->get(), nodeLoc(node)});
        return;
    }
    const toml::table* t = node.as_table();
    if (!t) {
        error("E0102", std::format("[dependencies].{} must be a version string or a table, found {}", key.str(),
                                   typeName(node)),
              nodeLoc(node), std::format("{} = \"*\"", key.str()));
        return;
    }
    static const std::vector<std::string> kKeys{"version", "features", "default_features", "targets",
                                                "release_in_debug", "platform", "manual", "prebuilt", "pkg_config", "link",
                                                "conan", "options", "nuget"};
    for (auto [kp, np] : ordered(*t)) {
        const std::string_view k = kp->str();
        if (k == "version") {
            if (auto v = getString(*kp, *np, where)) setVersion(*v);
        } else if (k == "features") {
            getStringList(*kp, *np, where, d.features);
            for (const auto& f : d.features)
                if (!validFeatureName(f.value))
                    error("E0104", std::format("'{}' is not a valid vcpkg feature name", f.value), f.loc);
        } else if (k == "default_features") {
            d.defaultFeatures = getBool(*kp, *np, where);
        } else if (k == "targets") {
            getStringList(*kp, *np, where, d.targets);
        } else if (k == "release_in_debug") {
            d.releaseInDebug = getBool(*kp, *np, where);
        } else if (k == "platform") {
            if (auto v = getString(*kp, *np, where)) {
                diag::SourceLoc base = v->loc;
                base.col += 1;
                auto e = parseCfg(v->value, base);
                if (!e) {
                    diags_.add(e.error());
                } else {
                    d.platformText = *v;
                    d.platform = std::move(*e);
                }
            }
        } else if (k == "manual") {
            d.manual = parseUsage(*kp, *np, where, "the installed triplet directory");
        } else if (k == "prebuilt") {
            d.prebuilt = parseUsage(*kp, *np, where, "the manifest and stay inside its folder");
        } else if (k == "pkg_config") {
            getStringList(*kp, *np, where, d.pkgConfig);
            if (np->is_array() && np->as_array()->empty())
                error("E0104", std::format("{}.pkg_config names no module", where), nodeLoc(*np), "pkg_config = [\"freetype2\"]");
        } else if (k == "link") {
            d.link = getBool(*kp, *np, where);
        } else if (k == "conan" || k == "nuget") {
            auto v = getString(*kp, *np, where);
            if (!v) continue;
            const auto slash = v->value.find('/');
            // Both end up in files or addresses that Windhover writes.
            const bool ok = slash != 0 && slash != std::string::npos && slash + 1 < v->value.size() &&
                            std::ranges::all_of(v->value, [&](char c) {
                                return std::isalnum(static_cast<unsigned char>(c)) ||
                                       std::string_view(k == "conan" ? "._+-/@[]<>=~^|*, " : "._+-/").contains(c);
                            }) && (k == "conan" || v->value.find('/', slash + 1) == std::string::npos);
            if (!ok)
                error("E0110", std::format("{}.{} \"{}\" is not a package and its version", where, k, v->value), v->loc,
                      k == "conan" ? "conan = \"zlib/1.3.1\"" : "nuget = \"Microsoft.Web.WebView2/1.0.4443.33\"");
            else (k == "conan" ? d.conan : d.nuget) = std::move(*v);
        } else if (k == "options") {
            getStringList(*kp, *np, where, d.options);
            for (const auto& o : d.options)
                if (!o.value.contains('=') || std::ranges::any_of(o.value, [](char c) { return static_cast<unsigned char>(c) < ' '; }))
                    error("E0110", std::format("{} option \"{}\" is not a name and a value", where, o.value), o.loc, "options = [\"shared=True\"]");
        } else {
            unknownKey(*kp, where, kKeys, {});
        }
    }
    if (!d.pkgConfig.empty()) {
        for (auto [kp, np] : ordered(*t))
            if (const std::string_view k = kp->str(); k != "pkg_config" && k != "link" && k != "platform")
                error("E0705", std::format("{} sets both 'pkg_config' and '{}'", where, k), keyLoc(*kp),
                      "a pkg_config dependency comes from the system, not from vcpkg; only 'link' and 'platform' go with it");
    } else if (d.prebuilt) {
        for (auto [kp, np] : ordered(*t))
            if (const std::string_view k = kp->str(); k != "prebuilt" && k != "platform")
                error("E0705", std::format("{} sets both 'prebuilt' and '{}'", where, k), keyLoc(*kp),
                      "a prebuilt dependency does not come from vcpkg; only 'platform' goes with it");
    } else if (t->contains("conan") || t->contains("nuget")) {
        const std::string_view source = t->contains("conan") ? "conan" : "nuget";
        for (auto [kp, np] : ordered(*t))
            if (const std::string_view k = kp->str(); k != source && k != "platform" && !(k == "options" && source == "conan"))
                error("E0705", std::format("{} sets both '{}' and '{}'", where, source, k), keyLoc(*kp),
                      source == "conan" ? "a Conan dependency does not come from vcpkg; only 'options' and 'platform' go with it"
                                        : "a NuGet dependency does not come from vcpkg; only 'platform' goes with it");
    } else if (!d.options.empty()) {
        error("E0705", std::format("{} sets 'options' without 'conan'", where), d.options.front().loc,
              "for a vcpkg package, use 'features'");
    } else if (d.link) {
        error("E0705", std::format("{} sets 'link' without 'pkg_config'", where), d.link->loc);
    }
}

std::optional<ManualUsage> Parser::parseUsage(const toml::key& key, const toml::node& node, const std::string& where,
                                              std::string_view base) {
    const toml::table* t = asTable(key, node, where);
    if (!t) return std::nullopt;
    ManualUsage mu;
    mu.loc = keyLoc(key);
    const std::string sub = std::format("{}.{}", where, key.str());
    static const std::vector<std::string> kKeys{"includes", "defines", "libs"};
    for (auto [kp, np] : ordered(*t)) {
        const std::string_view k = kp->str();
        if (k == "includes") {
            getStringList(*kp, *np, sub, mu.includes);
        } else if (k == "defines") {
            getStringList(*kp, *np, sub, mu.defines);
        } else if (k == "libs" && np->is_array()) {
            getStringList(*kp, *np, sub, mu.libs);
        } else if (k == "libs") {
            const toml::table* lt = asTable(*kp, *np, sub);
            if (!lt) continue;
            static const std::vector<std::string> kLibKeys{"debug", "release"};
            for (auto [k2, n2] : ordered(*lt)) {
                if (k2->str() == "debug") getStringList(*k2, *n2, sub + ".libs", mu.libsDebug);
                else if (k2->str() == "release") getStringList(*k2, *n2, sub + ".libs", mu.libsRelease);
                else unknownKey(*k2, sub + ".libs", kLibKeys, {});
            }
        } else {
            unknownKey(*kp, sub, kKeys, {});
        }
    }
    auto checkRel = [&](const StringList& list) {
        for (const auto& p : list)
            if (normalizeRel(p.value).empty())
                error("E0110",
                      std::format("{} path '{}' must be relative to {}", sub, p.value, base),
                      p.loc, "e.g. \"include\" or \"debug/lib/foo.lib\"");
    };
    checkRel(mu.includes);
    checkRel(mu.libs);
    checkRel(mu.libsDebug);
    checkRel(mu.libsRelease);
    return mu;
}

constexpr std::array kCacheBackends{EnumEntry<CacheBackend>{"none", CacheBackend::None},
                                    EnumEntry<CacheBackend>{"sccache", CacheBackend::Sccache},
                                    EnumEntry<CacheBackend>{"ccache", CacheBackend::Ccache},
                                    EnumEntry<CacheBackend>{"windhover", CacheBackend::Windhover}};
constexpr std::array kCacheModes{EnumEntry<CacheMode>{"auto", CacheMode::Auto},
                                 EnumEntry<CacheMode>{"read-only", CacheMode::ReadOnly},
                                 EnumEntry<CacheMode>{"read-write", CacheMode::ReadWrite}};

// The remote URL schemes each launcher understands.
bool remoteSchemeOk(CacheBackend b, std::string_view url) {
    const auto sep = url.find("://");
    if (sep == std::string_view::npos || sep == 0) return false;
    const std::string_view scheme = url.substr(0, sep);
    const std::string_view rest = url.substr(sep + 3);
    static constexpr std::array kSccache{"s3", "gs", "azblob", "redis", "rediss", "http", "https"};
    static constexpr std::array kCcache{"redis", "rediss", "http", "https", "file"};
    const auto has = [&](const auto& list) { return std::ranges::find(list, scheme) != list.end(); };
    if (b == CacheBackend::Sccache) return has(kSccache) && !rest.empty() && rest.front() != '/';
    if (b == CacheBackend::Ccache) return has(kCcache) && !rest.empty();
    // Windhover's own cache speaks the HTTP cache protocol (bazel-remote, REAPI front ends).
    if (b == CacheBackend::Windhover) return (scheme == "http" || scheme == "https") && !rest.empty() && rest.front() != '/';
    return false;
}

void Parser::parseCache(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"backend", "program", "remote", "mode", "portable"};
    CacheSettings c;
    c.loc = keyLoc(key);
    for (auto [kp, np] : ordered(*t)) {
        if (kp->str() == "backend") {
            if (const auto v = np->value<std::string_view>(); v == "kestrel" || v == "cmakeplus")
                c.backend = {CacheBackend::Windhover, nodeLoc(*np)};  // its former names
            else c.backend = getEnum(*kp, *np, "[cache]", kCacheBackends);
        }
        else if (kp->str() == "program") c.program = getString(*kp, *np, "[cache]");
        else if (kp->str() == "remote") c.remote = getString(*kp, *np, "[cache]");
        else if (kp->str() == "mode") c.mode = getEnum(*kp, *np, "[cache]", kCacheModes);
        else if (kp->str() == "portable") c.portable = getBool(*kp, *np, "[cache]");
        else unknownKey(*kp, "[cache]", kKeys, {});
    }
    if (c.program && !c.backend)
        error("E0108", "[cache] sets 'program' but not 'backend'", c.program->loc, "backend = \"sccache\"");
    const bool own = c.backend && c.backend->value == CacheBackend::Windhover;
    if (own && c.program)
        error("E0110", "[cache] backend \"windhover\" is built in and takes no 'program'", c.program->loc,
              "remove 'program'");

    if (const auto& r = c.remote) {
        if (!c.backend || c.backend->value == CacheBackend::None) {
            error("E0108", "[cache] sets 'remote' but no backend that can use it", r->loc, "backend = \"sccache\"");
        } else if (!remoteSchemeOk(c.backend->value, r->value)) {
            error("E0110",
                  std::format("[cache].remote '{}' is not a URL that {} can use", r->value, toString(c.backend->value)),
                  r->loc,
                  c.backend->value == CacheBackend::Sccache
                      ? "sccache takes s3://bucket/prefix, gs://bucket/prefix, azblob://container/prefix, redis://host, or https://host/path (WebDAV)"
                  : c.backend->value == CacheBackend::Ccache
                      ? "ccache takes http(s)://host/path, redis://host, or file:///path"
                      : "windhover takes http(s)://host[:port][/prefix] of an HTTP cache (bazel-remote, or a REAPI server's HTTP endpoint)");
        }
    }
    if (c.portable && (!c.backend || c.backend->value != CacheBackend::Windhover))
        error("E0110", "[cache].portable needs backend = \"windhover\"", c.portable->loc,
              "sccache and ccache have their own settings for this (SCCACHE_BASEDIRS, CCACHE_BASEDIR)");
    if (c.mode && !c.remote)
        error("E0108", "[cache] sets 'mode' but not 'remote'", c.mode->loc, "remote = \"s3://bucket/prefix\"");
    m.cache = std::move(c);
}

std::optional<UnitySettings> Parser::parseUnity(const toml::key& key, const toml::node& node, const std::string& where) {
    const std::string sub = where + ".unity";
    const toml::table* t = asTable(key, node, where);
    if (!t) return std::nullopt;
    static const std::vector<std::string> kKeys{"enabled", "batch"};
    UnitySettings u;
    u.loc = keyLoc(key);
    for (auto [kp, np] : ordered(*t)) {
        if (kp->str() == "enabled") {
            u.enabled = getBool(*kp, *np, sub);
        } else if (kp->str() == "batch") {
            u.batch = getInt(*kp, *np, sub);
            if (u.batch && (u.batch->value < 2 || u.batch->value > 1000)) {
                error("E0103", std::format("{}.batch must be between 2 and 1000", sub), u.batch->loc, "batch = 16");
                u.batch.reset();
            }
        } else {
            unknownKey(*kp, sub, kKeys, {});
        }
    }
    if (!u.enabled) error("E0108", std::format("{} is missing the required key 'enabled'", sub), u.loc, "unity = { enabled = true }");
    return u;
}

void Parser::parseVcpkg(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static constexpr std::array kModes{EnumEntry<VcpkgManifestMode>{"generated", VcpkgManifestMode::Generated},
                                       EnumEntry<VcpkgManifestMode>{"user", VcpkgManifestMode::User}};
    static constexpr std::array kLinkage{EnumEntry<Linkage>{"static", Linkage::Static},
                                         EnumEntry<Linkage>{"dynamic", Linkage::Dynamic}};
    static const std::vector<std::string> kKeys{"manifest", "baseline", "root", "binary_sources", "linkage",
                                                "release_in_debug"};
    VcpkgSettings v;
    v.loc = keyLoc(key);
    for (auto [kp, np] : ordered(*t)) {
        const std::string_view k = kp->str();
        if (k == "manifest") {
            v.manifest = getEnum(*kp, *np, "[vcpkg]", kModes);
        } else if (k == "baseline") {
            v.baseline = getString(*kp, *np, "[vcpkg]");
            if (v.baseline && !isHex40(v.baseline->value)) {
                error("E0110", std::format("[vcpkg].baseline = \"{}\" is not a 40-character git commit id",
                                           v.baseline->value),
                      v.baseline->loc, "use the vcpkg registry commit, e.g. `git -C $VCPKG_ROOT rev-parse HEAD`");
                v.baseline.reset();
            }
        } else if (k == "root") {
            v.root = getString(*kp, *np, "[vcpkg]");
        } else if (k == "binary_sources") {
            getStringList(*kp, *np, "[vcpkg]", v.binarySources);
        } else if (k == "linkage") {
            v.linkage = getEnum(*kp, *np, "[vcpkg]", kLinkage);
        } else if (k == "release_in_debug") {
            v.releaseInDebug = getBool(*kp, *np, "[vcpkg]");
        } else {
            unknownKey(*kp, "[vcpkg]", kKeys, {});
        }
    }
    m.vcpkg = std::move(v);
}

void Parser::parseGenerates(const toml::node& node, const std::string& where, Target& target) {
    const auto* arr = node.as_array();
    if (!arr) {
        error("E0102", std::format("{}.generate must be an array of tables; write [[target.{}.generate]]", where,
                                   target.name.value),
              nodeLoc(node));
        return;
    }
    static const std::vector<std::string> kKeys{"name", "tool", "args", "outputs", "public_headers", "restat",
                                                "cacheable", "for_each", "runtime_dir"};
    const std::string gwhere = std::format("{}.generate", where);
    for (const auto& item : *arr) {
        const auto* t = item.as_table();
        if (!t) {
            error("E0102", std::format("{} must contain tables", gwhere), nodeLoc(item));
            continue;
        }
        GenerateStep g;
        bool haveName = false, haveTool = false, haveOutputs = false;
        for (auto [kp, np] : ordered(*t)) {
            const std::string_view k = kp->str();
            if (k == "name") {
                if (auto v = getString(*kp, *np, gwhere)) g.name = *v, haveName = true;
            } else if (k == "tool") {
                if (auto v = getString(*kp, *np, gwhere)) g.tool = *v, haveTool = true;
            } else if (k == "args") {
                getStringList(*kp, *np, gwhere, g.args);
            } else if (k == "outputs") {
                haveOutputs = getStringList(*kp, *np, gwhere, g.outputs);
            } else if (k == "public_headers") {
                g.publicHeaders = getBool(*kp, *np, gwhere);
            } else if (k == "restat") {
                g.restat = getBool(*kp, *np, gwhere);
            } else if (k == "cacheable") {
                g.cacheable = getBool(*kp, *np, gwhere);
            } else if (k == "for_each") {
                getStringList(*kp, *np, gwhere, g.forEach);
            } else if (k == "runtime_dir") {
                g.runtimeDir = getString(*kp, *np, gwhere);
                if (g.runtimeDir && normalizeRel(g.runtimeDir->value).empty())
                    error("E0601", std::format("runtime_dir '{}' must be relative to the program's folder and stay inside it", g.runtimeDir->value), g.runtimeDir->loc);
            } else if (k == "pool") {
                error("E0004", std::format("'pool' in {} is part of the format but not implemented yet in this "
                                           "version of windhover", gwhere),
                      keyLoc(*kp));
            } else {
                unknownKey(*kp, gwhere, kKeys, {});
            }
        }
        const SourceLoc at = nodeLoc(item);
        if (!haveName) error("E0108", std::format("a generate step of [target.{}] is missing the required key 'name'", target.name.value), at, "name = \"version_header\"");
        if (!haveTool) error("E0108", std::format("a generate step of [target.{}] is missing the required key 'tool'", target.name.value), at, "tool = \"python\"");
        if (!haveOutputs || g.outputs.empty())
            error("E0108", std::format("a generate step of [target.{}] needs at least one entry in 'outputs'", target.name.value), at, "outputs = [\"version.h\"]");
        if (haveName && !validName(g.name.value, true))
            error("E0104", std::format("generate step name '{}' is not valid; use letters, digits, '_' and '-'", g.name.value), g.name.loc);
        for (const auto& o : target.generates)
            if (haveName && o.name.value == g.name.value)
                error("E0604", std::format("[target.{}] has two generate steps named '{}'", target.name.value, g.name.value), g.name.loc);
        // for_each steps are checked as the step of a made-up file.
        const GenerateStep c = g.forEach.empty() ? g : instantiate(g, "item.x");
        const std::string_view kPlaceholders = g.forEach.empty()
            ? "placeholders: ${in:path}, ${out:path}, ${gen_dir}, ${config}"
            : "placeholders: ${item}, ${name}, ${stem}, ${in:path}, ${out:path}, ${gen_dir}, ${config}";
        // Outputs stay inside the generated directory.
        for (const auto& o : c.outputs) {
            if (o.value.find("${") != std::string::npos)
                error("E0601", std::format("generate step '{}': output '{}' may only use ${{name}} and ${{stem}}, with for_each", g.name.value, o.value), o.loc);
            const std::string norm = normalizeRel(o.value);
            if (norm.empty())
                error("E0601", std::format("generate step '{}' writes '{}'; outputs must be relative to the generated directory", g.name.value, o.value), o.loc);
        }
        // Placeholders: known kinds, and ${out:x} must be a declared output.
        for (const auto& a : c.args) {
            auto ph = findPlaceholders(a.value);
            if (!ph) {
                error("E0601", std::format("generate step '{}': {}", g.name.value, ph.error()), a.loc,
                      std::string(kPlaceholders));
                continue;
            }
            for (const auto& p : *ph) {
                if (p.kind == Placeholder::Kind::Out &&
                    std::ranges::none_of(c.outputs, [&](const auto& o) { return normalizeRel(o.value) == normalizeRel(p.value) && !normalizeRel(p.value).empty(); }))
                    error("E0601", std::format("generate step '{}' uses ${{out:{}}}, which is not in its outputs", g.name.value, p.value), a.loc,
                          std::format("add \"{}\" to outputs", p.value));
                if (p.kind == Placeholder::Kind::In && (normalizeRel(p.value).empty()))
                    error("E0601", std::format("generate step '{}': input '{}' must be relative to the manifest directory and stay inside it", g.name.value, p.value), a.loc);
            }
        }
        target.generates.push_back(std::move(g));
    }
}

void Parser::parseConfigures(const toml::node& node, const std::string& where, Target& target) {
    const auto* arr = node.as_array();
    if (!arr) {
        error("E0102", std::format("{}.configure must be an array of tables; write [[target.{}.configure]]", where,
                                   target.name.value),
              nodeLoc(node));
        return;
    }
    static const std::vector<std::string> kKeys{"template", "output", "defines", "check_headers", "check_functions",
                                                "check_libraries", "public_headers"};
    const std::string cwhere = std::format("{}.configure", where);
    for (const auto& item : *arr) {
        const auto* t = item.as_table();
        if (!t) {
            error("E0102", std::format("{} must contain tables", cwhere), nodeLoc(item));
            continue;
        }
        GenerateStep g;
        ConfigureSpec c;
        std::optional<Located<std::string>> templ, output;
        for (auto [kp, np] : ordered(*t)) {
            const std::string_view k = kp->str();
            if (k == "template") templ = getString(*kp, *np, cwhere);
            else if (k == "output") output = getString(*kp, *np, cwhere);
            else if (k == "defines") getStringList(*kp, *np, cwhere, c.defines);
            else if (k == "check_headers") getStringList(*kp, *np, cwhere, c.checkHeaders);
            else if (k == "check_functions") getStringList(*kp, *np, cwhere, c.checkFunctions);
            else if (k == "check_libraries") getStringList(*kp, *np, cwhere, c.checkLibraries);
            else if (k == "public_headers") g.publicHeaders = getBool(*kp, *np, cwhere);
            else unknownKey(*kp, cwhere, kKeys, {});
        }
        for (const auto& [v, key] : {std::pair{&templ, "template"}, std::pair{&output, "output"}}) {
            if (!*v)
                error("E0108", std::format("a configure step of [target.{}] is missing the required key '{}'", target.name.value, key), nodeLoc(item));
            else if (normalizeRel((*v)->value).empty())
                error("E0601", std::format("configure {} '{}' must be a relative path that stays inside its folder", key, (*v)->value), (*v)->loc);
        }
        checkDefines(c.defines, cwhere);
        for (const auto& f : c.checkFunctions)
            if (!isCIdentifier(f.value))
                error("E0104", std::format("'{}' in check_functions is not a function name", f.value), f.loc);
        for (const auto& h : c.checkHeaders)
            if (h.value.empty() || h.value.find_first_of("<>\"\n") != std::string::npos)
                error("E0104", std::format("'{}' in check_headers is not a header name", h.value), h.loc, "write it without <> or quotes: \"sys/types.h\"");
        if (!templ || !output) continue;
        c.templ = *templ;
        g.name = *output;
        g.outputs.push_back(*output);
        g.configure = std::move(c);
        target.generates.push_back(std::move(g));
    }
}

void Parser::parseProject(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"name", "version", "languages", "cxx_std", "c_std"};
    bool haveName = false;
    for (auto [kp, np] : ordered(*t)) {
        const toml::key& k = *kp;
        const toml::node& n = *np;
        if (k.str() == "name") {
            if (auto s = getString(k, n, "[project]")) {
                haveName = true;
                if (!validName(s->value, false))
                    error("E0104",
                          std::format("[project].name = \"{}\" is not a valid name; use lowercase "
                                      "letters, digits, '_' and '-'",
                                      s->value),
                          s->loc);
                m.project.name = *s;
            }
        } else if (k.str() == "version") {
            m.project.version = getString(k, n, "[project]");
        } else if (k.str() == "cxx_std") {
            m.project.cxxStd = getEnum(k, n, "[project]", kCxxStd);
        } else if (k.str() == "c_std") {
            m.project.cStd = getEnum(k, n, "[project]", kCStd);
        } else if (k.str() == "languages") {
            StringList langs;
            if (getStringList(k, n, "[project]", langs)) {
                for (const auto& l : langs)
                    if (l.value != "c" && l.value != "c++")
                        error("E0103",
                              std::format("[project].languages contains \"{}\"; expected \"c\" or \"c++\"",
                                          l.value),
                              l.loc);
            }
        } else {
            unknownKey(k, "[project]", kKeys, {});
        }
    }
    if (!haveName)
        error("E0108", "[project] is missing the required key 'name'", keyLoc(key),
              "name = \"my-project\"");
}

void Parser::parseConfigs(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"inherits", "optimize", "debug_info", "runtime",
                                                "determinism", "defines", "unity", "link_mode", "lto", "lto_tests", "codegen", "function_edits"};
    for (auto [ckp, cnp] : ordered(*t)) {
        const std::string where = std::format("[configs.{}]", ckp->str());
        const toml::table* ct = asTable(*ckp, *cnp, "[configs]");
        if (!ct) continue;
        Config c;
        c.name = {std::string(ckp->str()), keyLoc(*ckp)};
        if (!validName(c.name.value, false))
            error("E0104",
                  std::format("config name '{}' is not valid; use lowercase letters, digits, '_' and '-'",
                              c.name.value),
                  c.name.loc);
        for (auto [kp, np] : ordered(*ct)) {
            const toml::key& k = *kp;
            const toml::node& n = *np;
            if (k.str() == "inherits")
                c.inherits = getString(k, n, where);
            else if (k.str() == "optimize")
                c.optimize = getEnum(k, n, where, kOptimize);
            else if (k.str() == "debug_info")
                c.debugInfo = getEnum(k, n, where, kDebugInfo, &kFutureDebugInfo);
            else if (k.str() == "runtime")
                c.runtime = getEnum(k, n, where, kRuntime);
            else if (k.str() == "determinism")
                c.determinism = getEnum(k, n, where, kDeterminism);
            else if (k.str() == "defines") {
                getStringList(k, n, where, c.defines);
                checkDefines(c.defines, where);
            }
            else if (k.str() == "unity")
                c.unity = parseUnity(k, n, where);
            else if (k.str() == "link_mode")
                c.linkMode = getEnum(k, n, where, kLinkMode);
            else if (k.str() == "lto")
                c.lto = getEnum(k, n, where, kLto);
            else if (k.str() == "lto_tests")
                c.ltoTests = getBool(k, n, where);
            else if (k.str() == "codegen")
                c.codegen = getEnum(k, n, where, kCodegen);
            else if (k.str() == "function_edits")
                c.functionEdits = getBool(k, n, where);
            else
                unknownKey(k, where, kKeys, kFutureConfigKeys);
        }
        m.configs.push_back(std::move(c));
    }
}

void Parser::parseDefaults(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"warnings", "warnings_as_errors", "exceptions",
                                                "rtti", "conformance", "utf8", "std_pch", "project_pch"};
    for (auto [kp, np] : ordered(*t)) {
        const toml::key& k = *kp;
        const toml::node& n = *np;
        auto& d = m.defaults;
        if (k.str() == "warnings")
            d.warnings = getEnum(k, n, "[defaults]", kWarnings);
        else if (k.str() == "warnings_as_errors")
            d.warningsAsErrors = getBool(k, n, "[defaults]");
        else if (k.str() == "exceptions")
            d.exceptions = getBool(k, n, "[defaults]");
        else if (k.str() == "rtti")
            d.rtti = getBool(k, n, "[defaults]");
        else if (k.str() == "conformance")
{
            static constexpr std::array kWords{EnumEntry<Conformance>{"clang-cl", Conformance::ClangCl}};
            if (n.is_string()) d.conformance = getEnum(k, n, "[defaults]", kWords);
            else if (const auto on = getBool(k, n, "[defaults]"))
                d.conformance = Located<Conformance>{on->value ? Conformance::On : Conformance::Off, on->loc};
        }
        else if (k.str() == "utf8")
            d.utf8 = getBool(k, n, "[defaults]");
        else if (k.str() == "std_pch")
            d.stdPch = getBool(k, n, "[defaults]");
        else if (k.str() == "project_pch")
            d.projectPch = getBool(k, n, "[defaults]");
        else
            unknownKey(k, "[defaults]", kKeys, {});
    }
}

void Parser::parseToolchain(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    static const std::vector<std::string> kKeys{"prefer", "linker", "platform"};
    for (auto [kp, np] : ordered(*t)) {
        if (kp->str() == "linker") {
            m.toolchain.linker = getString(*kp, *np, "[toolchain]");
            if (m.toolchain.linker && !std::set<std::string_view>{"auto", "bfd", "gold", "lld", "mold", "wild"}.contains(m.toolchain.linker->value))
                error("E0103",
                      std::format("[toolchain].linker is \"{}\"; expected one of: auto, bfd, gold, lld, mold, wild",
                                  m.toolchain.linker->value),
                      m.toolchain.linker->loc);
        } else if (kp->str() == "platform") {
            m.toolchain.platform = getString(*kp, *np, "[toolchain]");
        } else if (kp->str() == "prefer") {
            if (getStringList(*kp, *np, "[toolchain]", m.toolchain.prefer)) {
                for (auto& p : m.toolchain.prefer) {
                    if (p.value == "kestrel-clang" || p.value == "cmakeplus-clang") p.value = "windhover-clang";  // its former names
                    if (p.value != "msvc" && p.value != "clang-cl" && p.value != "clang" &&
                        p.value != "gcc" && p.value != "intel" && p.value != "windhover-clang")
                        error("E0103",
                              std::format("[toolchain].prefer contains \"{}\"; expected one of: msvc, "
                                          "clang-cl, clang, gcc, intel, windhover-clang",
                                          p.value),
                              p.loc);
                }
            }
        } else {
            unknownKey(*kp, "[toolchain]", kKeys, kFutureToolchainKeys);
        }
    }
}

void Parser::parseTargets(const toml::key& key, const toml::node& node, Manifest& m) {
    const toml::table* t = asTable(key, node, "the manifest root");
    if (!t) return;
    for (auto [kp, np] : ordered(*t)) {
        const toml::table* tt = asTable(*kp, *np, "[target]");
        if (!tt) continue;
        parseTarget(*kp, *tt, m);
    }
}

bool Parser::parseUsageKey(std::string_view name, const toml::key& k, const toml::node& n,
                           std::string_view where, Usage& u) {
    if (name == "includes") return getStringList(k, n, where, u.includes), true;
    if (name == "defines") return getStringList(k, n, where, u.defines), true;
    if (name == "compile_options") return getStringList(k, n, where, u.compileOptions), true;
    if (name == "link_options") return getStringList(k, n, where, u.linkOptions), true;
    if (name == "link_libraries") return getStringList(k, n, where, u.linkLibraries), true;
    return false;
}

namespace {
// In a [[when]] block, a list key written as "=name" replaces instead of appending.
std::string_view replaceKey(std::string_view k, When* when, std::string_view prefix) {
    if (when && k.starts_with('=')) {
        k.remove_prefix(1);
        when->replaced.push_back(std::string(prefix) + std::string(k));
    }
    return k;
}
}  // namespace

void Parser::parseUsageTable(const toml::key& key, const toml::node& node, std::string_view where, Usage& u,
                             When* when) {
    const toml::table* t = asTable(key, node, where);
    if (!t) return;
    static const std::vector<std::string> kKeys{"includes", "defines", "compile_options",
                                                "link_options", "link_libraries"};
    const std::string sub = std::format("{}.{}", where, key.str());
    const std::string prefix = std::string(key.str()) + ".";
    for (auto [kp, np] : ordered(*t)) {
        const std::string_view name = replaceKey(kp->str(), when, prefix);
        if (!parseUsageKey(name, *kp, *np, sub, u)) unknownKey(*kp, sub, kKeys, {});
    }
}

// E0421: NAME and NAME=value (or two values) in one list: the same precedence
// level, so neither can win (Doc 10 §10.4).
void Parser::checkDefines(const StringList& defines, std::string_view where) {
    std::map<std::string, const Located<std::string>*, std::less<>> seen;
    for (const auto& d : defines) {
        const std::string name = d.value.substr(0, d.value.find('='));
        auto [it, fresh] = seen.emplace(name, &d);
        if (fresh || it->second->value == d.value) continue;
        error("E0421",
              std::format("{} defines '{}' as both \"{}\" and \"{}\"", where, name, it->second->value, d.value),
              d.loc, "keep one of them, or move one into a [[when]] block or another visibility");
    }
}

void Parser::parseTarget(const toml::key& key, const toml::table& t, Manifest& m) {
    const std::string where = std::format("[target.{}]", key.str());
    Target target;
    target.name = {std::string(key.str()), keyLoc(key)};
    if (!validName(target.name.value, true))
        error("E0104",
              std::format("target name '{}' is not valid; use letters, digits, '_' and '-'",
                          target.name.value),
              target.name.loc);
    const bool haveType = parseTargetKeys(t, where, target, nullptr);
    if (!haveType)
        error("E0108", std::format("{} is missing the required key 'type'", where), target.name.loc,
              "type = \"executable\"   # or \"static\", \"shared\", \"test\"");
    checkDefines(target.privateUsage.defines, where);
    checkDefines(target.publicUsage.defines, std::format("[target.{}.public]", target.name.value));
    checkDefines(target.interfaceUsage.defines, std::format("[target.{}.interface]", target.name.value));
    for (const auto& w : target.whens) {
        checkDefines(w.overlay.privateUsage.defines, std::format("a [[target.{}.when]] block", target.name.value));
        checkDefines(w.overlay.publicUsage.defines, std::format("a [[target.{}.when]] block", target.name.value));
        checkDefines(w.overlay.interfaceUsage.defines, std::format("a [[target.{}.when]] block", target.name.value));
    }
    if (haveType && target.test && target.type.value != TargetType::Test)
        error("E0109",
              std::format("[target.{}.test] is only allowed on targets with type = \"test\"", target.name.value),
              target.test->loc, "set type = \"test\", or remove the [test] table");
    m.targets.push_back(std::move(target));
}

bool Parser::parseTargetKeys(const toml::table& t, const std::string& where, Target& target, When* when) {
    static const std::vector<std::string> kWhenKeys{
        "cfg", "sources", "exclude", "deps", "public_deps", "output_name", "subsystem",
        "includes", "defines", "compile_options", "link_options", "link_libraries",
        "public", "private", "interface", "packages", "public_packages", "std_pch", "generate", "configure"};
    bool haveType = false;
    for (auto [kp, np] : ordered(t)) {
        const toml::key& k = *kp;
        const toml::node& n = *np;
        const std::string s(replaceKey(k.str(), when, ""));
        if (when && s == "cfg") continue;  // handled by parseWhens
        if (s == "type") {
            if (when) {
                error("E0411", std::format("'type' cannot be set in {}; it is the same for every configuration", where), keyLoc(k));
                continue;
            }
            static constexpr auto future = kFutureTargetTypes;
            if (auto e = getEnum(k, n, where, kTargetTypes, &future)) target.type = *e;
            haveType = true;
        } else if (s == "sources") {
            getStringList(k, n, where, target.sources);
        } else if (s == "exclude") {
            getStringList(k, n, where, target.exclude);
        } else if (s == "deps") {
            getStringList(k, n, where, target.deps);
        } else if (s == "public_deps") {
            getStringList(k, n, where, target.publicDeps);
        } else if (s == "modules") {
            error("E0002", std::format("'modules' requires format >= 2 (this manifest has format = 1)"), keyLoc(k),
                  "C++ modules are reserved for a later format; remove the key for now");
        } else if (s == "packages") {
            getStringList(k, n, where, target.packages);
        } else if (s == "public_packages") {
            getStringList(k, n, where, target.publicPackages);
        } else if (s == "output_name") {
            target.outputName = getString(k, n, where);
        } else if (s == "subsystem") {
            target.subsystem = getEnum(k, n, where, kSubsystem);
        } else if (s == "public") {
            parseUsageTable(k, n, where, target.publicUsage, when);
        } else if (s == "private") {
            parseUsageTable(k, n, where, target.privateUsage, when);
        } else if (s == "interface") {
            parseUsageTable(k, n, where, target.interfaceUsage, when);
        } else if (s == "when" && !when) {
            parseWhens(k, n, where, target);
        } else if (s == "generate") {
            parseGenerates(n, where, target);
        } else if (s == "configure") {
            parseConfigures(n, where, target);
        } else if (s == "host_tool" && !when) {
            target.hostTool = getBool(k, n, where);
        } else if (s == "pch" && !when) {
            target.pch = getString(k, n, where);
        } else if (s == "pch_reuse_from" && !when) {
            target.pchReuseFrom = getString(k, n, where);
        } else if (s == "std_pch") {
            target.stdPch = getBool(k, n, where);
        } else if (s == "project_pch" && !when) {
            target.projectPch = getBool(k, n, where);
        } else if (s == "import_std" && !when) {
            target.importStd = getBool(k, n, where);
        } else if (s == "unity_exclude" && !when) {
            getStringList(k, n, where, target.unityExclude);
        } else if ((s == "host_tool" || s == "pch" || s == "pch_reuse_from" || s == "project_pch" ||
                    s == "import_std" || s == "unity_exclude") && when) {
            error("E0004", std::format("'{}' in {} is part of the format but not implemented yet in this "
                                       "version of windhover", s, where),
                  keyLoc(k));
        } else if (s == "test" && !when) {
            parseTestTable(k, n, where, target);
        } else if (s == "test") {
            error("E0004", std::format("'test' in {} is part of the format but not implemented yet in this "
                                       "version of windhover", where),
                  keyLoc(k));
        } else if (!parseUsageKey(s, k, n, where, target.privateUsage)) {
            unknownKey(k, where, when ? kWhenKeys : targetKeys(), kFutureTargetKeys);
        }
    }
    return haveType;
}

void Parser::parseTestTable(const toml::key& key, const toml::node& node, const std::string& where,
                            Target& target) {
    const toml::table* t = asTable(key, node, where);
    if (!t) return;
    static const std::vector<std::string> kKeys{"args", "timeout", "working_dir", "labels", "parallel_cases", "inputs"};
    const std::string sub = std::format("[target.{}.test]", target.name.value);
    TestSettings ts;
    ts.loc = keyLoc(key);
    for (auto [kp, np] : ordered(*t)) {
        const toml::key& k = *kp;
        const toml::node& n = *np;
        const std::string_view s = k.str();
        if (s == "args") {
            getStringList(k, n, sub, ts.args);
        } else if (s == "labels") {
            getStringList(k, n, sub, ts.labels);
        } else if (s == "timeout") {
            ts.timeout = getInt(k, n, sub);
            if (ts.timeout && ts.timeout->value <= 0) {
                error("E0103", std::format("{}.timeout must be a positive number of seconds", sub),
                      ts.timeout->loc, "timeout = 60");
                ts.timeout.reset();
            }
        } else if (s == "working_dir") {
            ts.workingDir = getString(k, n, sub);
        } else if (s == "parallel_cases") {
            if (const auto v = getBool(k, n, sub)) ts.parallelCases = v->value;
        } else if (s == "inputs") {
            StringList paths;
            if (getStringList(k, n, sub, paths)) ts.inputs = std::move(paths);
        } else {
            unknownKey(k, sub, kKeys, {});
        }
    }
    target.test = std::move(ts);
}

void Parser::parseWhens(const toml::key& key, const toml::node& node, const std::string& where, Target& target) {
    const auto* arr = node.as_array();
    if (!arr) {
        error("E0102", std::format("{}.when must be an array of tables; write [[target.{}.when]]", where,
                                   target.name.value),
              nodeLoc(node));
        return;
    }
    (void)key;
    for (const auto& item : *arr) {
        const auto* t = item.as_table();
        if (!t) {
            error("E0102", std::format("{}.when must contain tables", where), nodeLoc(item));
            continue;
        }
        When w;
        const std::string wwhere = std::format("{}.when", where);
        const toml::node* cfg = t->get("cfg");
        if (!cfg || !cfg->is_string()) {
            error(cfg ? "E0102" : "E0108",
                  cfg ? std::format("{}.cfg must be a string", wwhere)
                      : std::format("a [[when]] block of {} is missing the required key 'cfg'", where),
                  cfg ? nodeLoc(*cfg) : nodeLoc(item), "cfg = 'all(windows, config = \"release\")'");
            continue;
        }
        w.cfgText = {cfg->as_string()->get(), nodeLoc(*cfg)};
        diag::SourceLoc base = w.cfgText.loc;
        base.col += 1;  // skip the opening quote
        auto parsed = parseCfg(w.cfgText.value, base);
        if (!parsed) {
            diags_.add(parsed.error());
            continue;
        }
        w.cfg = std::move(*parsed);
        w.overlay.name = target.name;
        parseTargetKeys(*t, wwhere, w.overlay, &w);
        target.whens.push_back(std::move(w));
    }
}

void Parser::validateReferences(const Manifest& m) {
    // [dependencies] versions are vcpkg "version>=" constraints, which need a baseline.
    const bool generatedVcpkg = !m.vcpkg || !m.vcpkg->manifest ||
                                m.vcpkg->manifest->value == VcpkgManifestMode::Generated;
    if (generatedVcpkg && !(m.vcpkg && m.vcpkg->baseline)) {
        for (const auto& d : m.dependencies) {
            if (!d.version) continue;
            error("E0702",
                  std::format("[dependencies].{} has a version constraint, but [vcpkg] has no baseline", d.name.value),
                  d.version->loc,
                  "set [vcpkg] baseline = \"<vcpkg registry commit>\", or write \"*\" to use the "
                  "version of the vcpkg checkout");
            break;
        }
    }
    // Configs: inherits must name another config (built-in or declared) and not form a cycle.
    std::vector<std::string> configNames{"debug", "release"};
    for (const auto& c : m.configs)
        if (std::ranges::find(configNames, c.name.value) == configNames.end())
            configNames.push_back(c.name.value);
    for (const auto& c : m.configs) {
        if (!c.inherits) continue;
        if (std::ranges::find(configNames, c.inherits->value) == configNames.end()) {
            std::string help;
            if (auto d = diag::didYouMean(c.inherits->value, configNames))
                help = std::format("did you mean '{}'?", *d);
            error("E0105",
                  std::format("[configs.{}] inherits from unknown config '{}'", c.name.value,
                              c.inherits->value),
                  c.inherits->loc, help);
        } else if (c.inherits->value == c.name.value) {
            error("E0106", std::format("[configs.{}] inherits from itself", c.name.value), c.inherits->loc);
        }
    }
    // Inheritance cycles among declared configs.
    for (const auto& c : m.configs) {
        std::set<std::string> seen{c.name.value};
        std::string chain = c.name.value;
        const Config* cur = &c;
        while (cur && cur->inherits) {
            const std::string& parent = cur->inherits->value;
            if (parent == cur->name.value) break;  // reported above
            chain += " -> " + parent;
            if (!seen.insert(parent).second) {
                error("E0106",
                      std::format("[configs.{}] has a cyclic 'inherits' chain: {}", c.name.value, chain),
                      c.inherits->loc);
                break;
            }
            auto it = std::ranges::find_if(m.configs, [&](const Config& x) { return x.name.value == parent; });
            cur = it == m.configs.end() ? nullptr : &*it;
        }
    }

    if (opts_.checkReferences) validateTargets(m);
}

void Parser::validateTargets(const Manifest& m) {
    // Targets: deps must name local targets that are libraries.
    std::map<std::string, const Target*, std::less<>> byName;
    std::vector<std::string> names;
    for (const auto& t : m.targets) {
        byName[t.name.value] = &t;
        names.push_back(t.name.value);
    }
    for (const auto& t : m.targets) {
        auto check = [&](const StringList& list) {
            for (const auto& d : list) {
                auto it = byName.find(d.value);
                if (it == byName.end()) {
                    std::string help;
                    if (auto s = diag::didYouMean(d.value, names))
                        help = std::format("did you mean '{}'?", *s);
                    error("E0201",
                          std::format("target '{}' depends on unknown target '{}'", t.name.value, d.value),
                          d.loc, help);
                } else if (it->second->type.value == TargetType::Executable ||
                           it->second->type.value == TargetType::Test) {
                    error("E0203",
                          std::format("'{}' depends on {} '{}'; only libraries can be linked", t.name.value,
                                      it->second->type.value == TargetType::Test ? "test" : "executable",
                                      d.value),
                          d.loc);
                } else if (d.value == t.name.value) {
                    error("E2001", std::format("target '{}' depends on itself", t.name.value), d.loc);
                }
            }
        };
        check(t.deps);
        check(t.publicDeps);
        auto checkPkgs = [&](const StringList& list) {
            for (const auto& r : list) {
                const PackageRef ref = parsePackageRef(r.value);
                if (ref.port.empty()) {
                    error("E0110", std::format("'{}' is not a package reference", r.value), r.loc,
                          "write \"port\" or \"port::Target\"");
                    continue;
                }
                const auto dep = std::ranges::find_if(m.dependencies,
                                                      [&](const Dependency& d) { return d.name.value == ref.port; });
                if (dep == m.dependencies.end()) {
                    std::vector<std::string> ports;
                    for (const auto& d : m.dependencies) ports.push_back(d.name.value);
                    std::string help;
                    if (auto s2 = diag::didYouMean(ref.port, ports))
                        help = std::format("did you mean '{}'?", *s2);
                    else
                        help = std::format("declare it:\n\n    [dependencies]\n    {} = \"*\"", ref.port);
                    error("E0204",
                          std::format("target '{}' uses package '{}', which is not in [dependencies]", t.name.value,
                                      ref.port),
                          r.loc, help);
                } else if (!ref.qualified && ref.target.empty() && byName.contains(ref.port)) {
                    error("E0202",
                          std::format("'{}' is both a target ({}:{}) and a package", ref.port,
                                      byName.at(ref.port)->name.loc.file, byName.at(ref.port)->name.loc.line),
                          r.loc, std::format("write 'pkg:{}' or rename the target", ref.port));
                }
            }
        };
        checkPkgs(t.packages);
        checkPkgs(t.publicPackages);
        // Precompiled headers (Doc 8 §8.6).
        if (t.pch && t.pchReuseFrom)
            error("E0422", std::format("[target.{}] sets both 'pch' and 'pch_reuse_from'", t.name.value),
                  t.pchReuseFrom->loc, "keep one: its own header, or another target's precompiled header");
        auto checkStdPch = [&](const std::optional<Located<bool>>& sp) {
            if (sp && sp->value && (t.pch || t.pchReuseFrom))
                error("E0425", std::format("[target.{}] sets both 'std_pch' and '{}'", t.name.value, t.pch ? "pch" : "pch_reuse_from"),
                      sp->loc, "a target has one precompiled header: put the standard headers in your own pch header instead");
        };
        checkStdPch(t.stdPch);
        for (const auto& w : t.whens) checkStdPch(w.overlay.stdPch);
        if (t.pchReuseFrom && !(t.pch)) {
            const auto& r = *t.pchReuseFrom;
            auto it = byName.find(r.value);
            if (it == byName.end()) {
                std::string help;
                if (auto s2 = diag::didYouMean(r.value, names)) help = std::format("did you mean '{}'?", *s2);
                error("E0201", std::format("target '{}' reuses the PCH of unknown target '{}'", t.name.value, r.value), r.loc, help);
            } else if (r.value == t.name.value) {
                error("E0423", std::format("target '{}' cannot reuse its own precompiled header", t.name.value), r.loc);
            } else if (!it->second->pch && !(it->second->stdPch && it->second->stdPch->value)) {
                error("E0423", std::format("target '{}' reuses the precompiled header of '{}', which has no 'pch'", t.name.value, r.value),
                      r.loc, std::format("set pch = \"...\" in [target.{}]", r.value));
            }
        }
        std::vector<const GenerateStep*> steps;
        for (const auto& g : t.generates) steps.push_back(&g);
        for (const auto& w : t.whens)
            for (const auto& g : w.overlay.generates) steps.push_back(&g);
        for (const auto* step : steps) {
            const GenerateStep& g = *step;
            if (g.runtimeDir && t.type.value != TargetType::Executable && t.type.value != TargetType::Test)
                error("E0608", std::format("generate step '{}' sets runtime_dir, but [target.{}] is not a program", g.name.value, t.name.value),
                      g.runtimeDir->loc, "move the step to the executable that reads the files");
            if (g.tool.value.empty()) continue;
            if (std::ranges::any_of(m.tools, [&](const ToolDecl& d) { return d.name.value == g.tool.value; }))
                continue;
            auto it = byName.find(g.tool.value);
            if (it != byName.end() && it->second->type.value == TargetType::Executable &&
                it->second->hostTool && it->second->hostTool->value)
                continue;
            std::string help;
            if (it != byName.end() && it->second->type.value == TargetType::Executable) {
                help = std::format("set host_tool = true in [target.{}] to run it as a generator", g.tool.value);
            } else {
                std::vector<std::string> candidates;
                for (const auto& d : m.tools) candidates.push_back(d.name.value);
                if (auto d = diag::didYouMean(g.tool.value, candidates))
                    help = std::format("did you mean '{}'?", *d);
                else
                    help = std::format("declare it:\n\n    [tools.{}]\n    find = [\"{}\"]", g.tool.value, g.tool.value);
            }
            error("E0602",
                  std::format("tool '{}' is not a host_tool target and not in [tools]", g.tool.value), g.tool.loc,
                  help);
        }
        if (t.hostTool && t.hostTool->value && t.type.value != TargetType::Executable)
            error("E0605", std::format("host_tool = true on [target.{}], which is not an executable", t.name.value),
                  t.hostTool->loc);
        for (const auto& w : t.whens) {
            check(w.overlay.deps);
            check(w.overlay.publicDeps);
            checkPkgs(w.overlay.packages);
            checkPkgs(w.overlay.publicPackages);
        }
    }
}

}  // namespace

std::string_view toString(CacheBackend b) noexcept { return nameOf(kCacheBackends, b); }
std::string_view toString(CacheMode b) noexcept { return nameOf(kCacheModes, b); }

PackageRef parsePackageRef(std::string_view ref) {
    PackageRef r;
    if (ref.starts_with("pkg:")) {
        r.qualified = true;
        ref.remove_prefix(4);
    }
    const auto sep = ref.find("::");
    r.port = std::string(ref.substr(0, sep));
    if (sep != std::string_view::npos) {
        r.target = std::string(ref.substr(sep + 2));
        if (r.target.empty()) r.port.clear();
    }
    return r;
}

std::expected<std::vector<Placeholder>, std::string> findPlaceholders(std::string_view arg) {
    std::vector<Placeholder> out;
    std::size_t pos = 0;
    while ((pos = arg.find("${", pos)) != std::string_view::npos) {
        const auto close = arg.find('}', pos);
        if (close == std::string_view::npos) return std::unexpected(std::format("unterminated placeholder in '{}'", arg));
        const std::string_view body = arg.substr(pos + 2, close - pos - 2);
        Placeholder p;
        p.begin = pos;
        p.end = close + 1;
        if (body.starts_with("in:")) {
            p.kind = Placeholder::Kind::In;
            p.value = std::string(body.substr(3));
        } else if (body.starts_with("out:")) {
            p.kind = Placeholder::Kind::Out;
            p.value = std::string(body.substr(4));
        } else if (body == "gen_dir") {
            p.kind = Placeholder::Kind::GenDir;
        } else if (body == "config") {
            p.kind = Placeholder::Kind::Config;
        } else {
            return std::unexpected(std::format("unknown placeholder '${{{}}}'", body));
        }
        if ((p.kind == Placeholder::Kind::In || p.kind == Placeholder::Kind::Out) && p.value.empty())
            return std::unexpected(std::format("placeholder '${{{}}}' needs a path", body));
        out.push_back(std::move(p));
        pos = close + 1;
    }
    return out;
}

GenerateStep instantiate(const GenerateStep& step, const std::string& file) {
    const std::string name = file.substr(file.rfind('/') + 1);
    const std::string stem = name.substr(0, name.rfind('.') == 0 ? std::string::npos : name.rfind('.'));
    GenerateStep g = step;
    g.forEach.clear();
    g.name.value += ":" + name;
    for (auto* list : {&g.args, &g.outputs})
        for (auto& v : *list)
            for (const auto& [key, value] : {std::pair<std::string_view, std::string>{"${item}", "${in:" + file + "}"},
                                             {"${name}", name}, {"${stem}", stem}})
                for (std::size_t at = 0; (at = v.value.find(key, at)) != std::string::npos; at += value.size())
                    v.value.replace(at, key.size(), value);
    return g;
}

std::string_view toString(TargetType v) noexcept { return nameOf(kTargetTypes, v); }
std::string_view toString(Optimize v) noexcept { return nameOf(kOptimize, v); }
std::string_view toString(DebugInfo v) noexcept { return nameOf(kDebugInfo, v); }
std::string_view toString(Runtime v) noexcept { return nameOf(kRuntime, v); }
std::string_view toString(Warnings v) noexcept { return nameOf(kWarnings, v); }
std::string_view toString(Subsystem v) noexcept { return nameOf(kSubsystem, v); }
std::string_view toString(CxxStd v) noexcept { return nameOf(kCxxStd, v); }
std::string_view toString(CStd v) noexcept { return nameOf(kCStd, v); }
std::string_view toString(Determinism v) noexcept { return nameOf(kDeterminism, v); }

namespace {
void mergeList(StringList& dst, const StringList& src, bool replace) {
    if (replace) dst.clear();
    dst.insert(dst.end(), src.begin(), src.end());
}

bool isReplaced(const When& w, std::string_view key) {
    return std::ranges::find(w.replaced, key) != w.replaced.end();
}

void mergeUsage(Usage& dst, const Usage& src, const When& w, std::string_view prefix,
                std::string_view altPrefix = {}) {
    auto r = [&](std::string_view k) {
        return isReplaced(w, std::string(prefix) + std::string(k)) ||
               (!altPrefix.empty() && isReplaced(w, std::string(altPrefix) + std::string(k)));
    };
    mergeList(dst.includes, src.includes, r("includes"));
    mergeList(dst.defines, src.defines, r("defines"));
    mergeList(dst.compileOptions, src.compileOptions, r("compile_options"));
    mergeList(dst.linkOptions, src.linkOptions, r("link_options"));
    mergeList(dst.linkLibraries, src.linkLibraries, r("link_libraries"));
}

// Scalar override: the first matching block that sets the key wins the slot;
// a later matching block with a different value is E0420.
template <class T, class Show>
std::optional<diag::Error> mergeScalar(std::optional<Located<T>>& dst, std::optional<SourceLoc>& setBy,
                                       const std::optional<Located<T>>& src, std::string_view key,
                                       const std::string& target, Show show) {
    if (!src) return std::nullopt;
    if (setBy && dst && !(dst->value == src->value)) {
        auto e = diag::makeError(
            "E0420", std::format("two matching [[when]] blocks of [target.{}] set '{}' to different values", target, key));
        e.withLoc(src->loc).withLabel(std::format("sets '{}'", show(src->value)));
        e.withNote(std::format("'{}' was already set to '{}' at {}:{}", key, show(dst->value), setBy->file, setBy->line));
        e.withHelp("make the cfg conditions mutually exclusive");
        return e;
    }
    dst = src;
    setBy = src->loc;
    return std::nullopt;
}
}  // namespace

diag::Result<Target> applyWhens(const Target& t, const CfgContext& ctx) {
    Target out = t;
    out.whens.clear();
    std::optional<SourceLoc> outputNameBy, subsystemBy, stdPchBy;
    for (const When& w : t.whens) {
        if (!evalCfg(w.cfg, ctx)) continue;
        const Target& o = w.overlay;
        mergeList(out.sources, o.sources, isReplaced(w, "sources"));
        mergeList(out.exclude, o.exclude, isReplaced(w, "exclude"));
        mergeList(out.deps, o.deps, isReplaced(w, "deps"));
        mergeList(out.publicDeps, o.publicDeps, isReplaced(w, "public_deps"));
        mergeList(out.packages, o.packages, isReplaced(w, "packages"));
        mergeList(out.publicPackages, o.publicPackages, isReplaced(w, "public_packages"));
        out.generates.insert(out.generates.end(), o.generates.begin(), o.generates.end());
        // Top-level usage keys and [private] both land in privateUsage, so
        // "=defines" and "=private.defines" both replace it.
        mergeUsage(out.privateUsage, o.privateUsage, w, "", "private.");
        mergeUsage(out.publicUsage, o.publicUsage, w, "public.");
        mergeUsage(out.interfaceUsage, o.interfaceUsage, w, "interface.");
        if (auto e = mergeScalar(out.outputName, outputNameBy, o.outputName, "output_name", t.name.value,
                                 [](const std::string& v) { return v; }))
            return diag::fail(std::move(*e));
        if (auto e = mergeScalar(out.stdPch, stdPchBy, o.stdPch, "std_pch", t.name.value,
                                 [](bool v) { return std::string(v ? "true" : "false"); }))
            return diag::fail(std::move(*e));
        if (auto e = mergeScalar(out.subsystem, subsystemBy, o.subsystem, "subsystem", t.name.value,
                                 [](Subsystem v) { return std::string(toString(v)); }))
            return diag::fail(std::move(*e));
    }
    return out;
}

std::optional<Manifest> parse(std::string_view text, std::string displayPath, diag::Diagnostics& diags,
                              ParseOptions options) {
    Parser p(std::move(displayPath), diags, options);
    return p.run(text);
}

std::optional<Manifest> parseTable(const toml::table& root, std::string displayPath, diag::Diagnostics& diags, ParseOptions options) {
    Parser p(std::move(displayPath), diags, options);
    return p.run(root);
}

void validateTargetReferences(const Manifest& m, diag::Diagnostics& diags) {
    Parser p(m.path, diags);
    p.validateTargets(m);
}

std::optional<Manifest> load(const std::filesystem::path& manifestFile, std::string displayPath,
                             diag::Diagnostics& diags) {
    auto text = platform::readFile(manifestFile);
    if (!text) {
        diags.add(text.error());
        return std::nullopt;
    }
    auto m = parse(*text, std::move(displayPath), diags);
    if (m) m->dir = std::filesystem::absolute(manifestFile).parent_path();
    return m;
}

}  // namespace windhover::manifest
