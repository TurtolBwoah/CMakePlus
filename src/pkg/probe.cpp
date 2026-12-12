#include <cmakeplus/pkg/probe.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/pkg/cps.hpp>
#include <cmakeplus/pkg/json.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <system_error>

namespace cmakeplus::pkg {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- PackageSet

const ResolvedRef* PackageSet::find(std::string_view ref) const {
    const std::string n = normalizeRef(ref);
    for (const auto& r : refs)
        if (r.ref == n) return &r;
    return nullptr;
}

const PackageUsage* PackageSet::usage(std::string_view ref, bool debugRuntime) const {
    const ResolvedRef* r = find(ref);
    if (!r) return nullptr;
    const bool release = !debugRuntime || releaseOnly || std::ranges::contains(releaseInDebug, r->port);
    return release ? &r->release : &r->debug;
}

const std::string& PackageSet::binDir(std::string_view ref, bool debugRuntime) const {
    const ResolvedRef* r = find(ref);
    const bool release = !r || !debugRuntime || releaseOnly || std::ranges::contains(releaseInDebug, r->port);
    return release ? releaseBinDir : debugBinDir;
}

std::string normalizeRef(std::string_view ref) {
    const auto p = manifest::parsePackageRef(ref);
    return p.target.empty() ? p.port : p.port + "::" + p.target;
}

std::vector<std::string> referencedPackages(const manifest::Manifest& m) {
    std::set<std::string> out;
    auto add = [&](const manifest::StringList& l) {
        for (const auto& r : l) out.insert(normalizeRef(r.value));
    };
    for (const auto& t : m.targets) {
        add(t.packages);
        add(t.publicPackages);
        for (const auto& w : t.whens) {
            add(w.overlay.packages);
            add(w.overlay.publicPackages);
        }
    }
    return {out.begin(), out.end()};
}

// ---------------------------------------------------------------- usage files

namespace {
std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

bool startsCommand(std::string_view line) {
    std::size_t i = 0;
    if (line.empty() || !(std::isalpha(static_cast<unsigned char>(line[0])) || line[0] == '_')) return false;
    while (i < line.size() && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_')) ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    return i < line.size() && line[i] == '(';
}

// Paren depth change of a line of CMake code, ignoring quoted text and comments.
int parenDelta(std::string_view line, bool& inQuote) {
    int d = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (inQuote) {
            if (c == '\\') ++i;
            else if (c == '"') inQuote = false;
            continue;
        }
        if (c == '"') inQuote = true;
        else if (c == '#') break;
        else if (c == '(') ++d;
        else if (c == ')') --d;
    }
    return d;
}
}  // namespace

std::vector<std::vector<std::string>> parseUsageBlocks(std::string_view text) {
    std::vector<std::vector<std::string>> blocks;
    std::vector<std::string> cur;
    std::string cmd;
    int depth = 0;
    bool inQuote = false;
    std::size_t start = 0;
    auto endBlock = [&] {
        if (!cur.empty()) blocks.push_back(std::move(cur));
        cur.clear();
    };
    while (start <= text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view raw = text.substr(start, end - start);
        start = end + 1;
        const std::string_view line = trim(raw);
        if (depth > 0) {
            cmd += "\n";
            cmd += line;
            depth += parenDelta(line, inQuote);
            if (depth <= 0) {
                cur.push_back(std::move(cmd));
                cmd.clear();
                depth = 0;
            }
            continue;
        }
        if (line.empty()) continue;
        if (startsCommand(line)) {
            inQuote = false;
            depth = parenDelta(line, inQuote);
            if (depth <= 0) {
                cur.emplace_back(line);
                depth = 0;
            } else {
                cmd = std::string(line);
            }
            continue;
        }
        endBlock();  // prose or a comment separates alternatives
        if (end == text.size()) break;
    }
    if (depth > 0 && !cmd.empty()) cur.push_back(std::move(cmd));
    endBlock();
    return blocks;
}

std::vector<std::string> configPackages(const fs::path& instRoot, std::string_view port, std::string_view triplet) {
    std::vector<std::string> out;
    std::error_code ec;
    const fs::path info = instRoot / "vcpkg" / "info";
    const std::string prefix = std::string(port) + "_";
    const std::string suffix = "_" + std::string(triplet) + ".list";
    for (fs::directory_iterator it(info, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = platform::toUtf8(it->path().filename());
        if (!name.starts_with(prefix) || !name.ends_with(suffix)) continue;
        // The version must not contain '_' tails of another port name ("boost_" vs "boost-x_").
        auto text = platform::readFile(it->path());
        if (!text) continue;
        std::istringstream in(*text);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto slash = line.rfind('/');
            const std::string file = line.substr(slash == std::string::npos ? 0 : slash + 1);
            if (line.find("/share/") == std::string::npos) continue;
            std::string pkg;
            if (file.ends_with("Config.cmake") && file.size() > 12) pkg = file.substr(0, file.size() - 12);
            else if (file.ends_with("-config.cmake") && file.size() > 13) pkg = file.substr(0, file.size() - 13);
            if (pkg.empty() || pkg.ends_with("-") ) continue;
            if (std::ranges::find(out, pkg) == out.end()) out.push_back(pkg);
        }
    }
    std::ranges::sort(out);
    return out;
}

std::vector<std::string> splitFragment(std::string_view f) {
    std::vector<std::string> out;
    std::string cur;
    bool have = false, quote = false;
    for (const char c : f) {
        if (c == '"') {
            quote = !quote;
            have = true;
        } else if (!quote && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (have) out.push_back(std::move(cur));
            cur.clear();
            have = false;
        } else {
            cur += c;
            have = true;
        }
    }
    if (have) out.push_back(std::move(cur));
    return out;
}

// ---------------------------------------------------------------- serialization

std::string serialize(const PackageSet& s) {
    std::string out = "cmakeplus-pkgs 1\n";
    for (const auto& r : s.refs) {
        out += std::format("R\t{}\t{}\t{}\n", r.ref, r.port, r.how);
        for (const auto& t : r.cmakeTargets) out += std::format("T\t{}\n", t);
        for (const auto& [tag, u] : {std::pair{'d', &r.debug}, std::pair{'r', &r.release}}) {
            for (const auto& v : u->includes) out += std::format("{}I\t{}\n", tag, v);
            for (const auto& v : u->defines) out += std::format("{}D\t{}\n", tag, v);
            for (const auto& v : u->compileOptions) out += std::format("{}C\t{}\n", tag, v);
            for (const auto& v : u->linkItems) out += std::format("{}L\t{}\n", tag, v);
            for (const auto& v : u->runtimeDlls) out += std::format("{}X\t{}\n", tag, v);
        }
    }
    return out;
}

std::optional<PackageSet> deserialize(std::string_view text) {
    PackageSet s;
    std::size_t start = 0;
    bool header = false;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view line = text.substr(start, end - start);
        start = end + 1;
        if (!header) {
            if (line != "cmakeplus-pkgs 1") return std::nullopt;
            header = true;
            continue;
        }
        const auto tab = line.find('\t');
        if (tab == std::string_view::npos) return std::nullopt;
        const std::string_view tag = line.substr(0, tab);
        const std::string value(line.substr(tab + 1));
        if (tag == "R") {
            ResolvedRef r;
            const auto t2 = value.find('\t');
            const auto t3 = t2 == std::string::npos ? t2 : value.find('\t', t2 + 1);
            if (t3 == std::string::npos) return std::nullopt;
            r.ref = value.substr(0, t2);
            r.port = value.substr(t2 + 1, t3 - t2 - 1);
            r.how = value.substr(t3 + 1);
            s.refs.push_back(std::move(r));
            continue;
        }
        if (s.refs.empty()) return std::nullopt;
        auto& r = s.refs.back();
        if (tag == "T") {
            r.cmakeTargets.push_back(value);
            continue;
        }
        if (tag.size() != 2 || (tag[0] != 'd' && tag[0] != 'r')) return std::nullopt;
        PackageUsage& u = tag[0] == 'd' ? r.debug : r.release;
        switch (tag[1]) {
            case 'I': u.includes.push_back(value); break;
            case 'D': u.defines.push_back(value); break;
            case 'C': u.compileOptions.push_back(value); break;
            case 'L': u.linkItems.push_back(value); break;
            case 'X': u.runtimeDlls.push_back(value); break;
            default: return std::nullopt;
        }
    }
    if (!header) return std::nullopt;
    return s;
}

// ---------------------------------------------------------------- the probe

namespace {

constexpr int kProbeVersion = 1;

std::string cmakeQuote(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\' || c == '$' || c == ';') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::string regexEscape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (std::string_view(".+*?^$()[]{}|\\").find(c) != std::string_view::npos) out += '\\';
        out += c;
    }
    return out;
}

bool isNamespacedTarget(std::string_view t) {
    const auto sep = t.find("::");
    if (sep == std::string_view::npos || sep == 0 || sep + 2 >= t.size()) return false;
    return std::ranges::all_of(t, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '+' || c == '-' || c == ':';
    });
}

// Rewrites one usage-file command for the probe: find_package loses REQUIRED
// (alternatives must be allowed to fail), target_* commands act on `probe`.
std::string rewriteCommand(const std::string& cmd, const std::string& probe, std::vector<std::string>& targets) {
    const auto open = cmd.find('(');
    std::string name(trim(std::string_view(cmd).substr(0, open)));
    std::string lower = name;
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto close = cmd.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) return {};
    auto args = splitFragment(std::string_view(cmd).substr(open + 1, close - open - 1));
    if (lower == "find_package") {
        std::erase(args, "REQUIRED");
        if (std::ranges::find(args, "QUIET") == args.end()) args.emplace_back("QUIET");
    } else if (lower.starts_with("target_") && !args.empty()) {
        args[0] = probe;
        if (lower == "target_link_libraries")
            for (const auto& a : args)
                if (isNamespacedTarget(a)) targets.push_back(a);
    } else if (lower == "add_executable" || lower == "add_library" || lower == "project" ||
               lower == "cmake_minimum_required") {
        return {};
    }
    std::string out = name + "(";
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i) out += ' ';
        // Keep variable references and generator expressions unquoted only
        // if they were; plain words never need quotes.
        const auto& a = args[i];
        const bool plain = std::ranges::all_of(a, [](char c) { return !std::isspace(static_cast<unsigned char>(c)) && c != '"' && c != '#'; });
        out += plain ? a : cmakeQuote(a);
    }
    return out + ")";
}

struct RefPlan {
    std::string ref, port, selector;
    std::vector<std::string> overrides;  // [dependencies.X] targets
};

std::string probeSubdir(const RefPlan& p, std::size_t i, const fs::path& instDir,
                        const std::vector<std::string>& configPkgs) {
    const std::string probe = std::format("p_{}", i);
    std::string s = std::format("# package reference: {}\n", p.ref);
    s += std::format("add_executable({} ../probe.cpp)\n", probe);
    s += "set(_cmp_done FALSE)\nset(_cmp_how \"\")\nset(_cmp_targets \"\")\nset(_cmp_missing \"\")\n";

    std::vector<std::vector<std::string>> blocks;
    if (auto usage = platform::readFile(instDir / "share" / p.port / "usage")) blocks = parseUsageBlocks(*usage);

    auto findAll = [&] {
        std::string f;
        for (const auto& pkg : configPkgs) f += std::format("find_package({} CONFIG QUIET)\n", pkg);
        for (const auto& b : blocks)
            for (const auto& c : b) {
                std::vector<std::string> ignored;
                auto lower = c.substr(0, c.find('('));
                std::ranges::transform(lower, lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                if (trim(lower) == "find_package") f += rewriteCommand(c, probe, ignored) + "\n";
            }
        return f;
    };

    if (!p.overrides.empty() || !p.selector.empty()) {
        s += findAll();
        s += "get_directory_property(_cmp_all IMPORTED_TARGETS)\n";
        if (!p.overrides.empty()) {
            s += "foreach(_t IN ITEMS";
            for (const auto& t : p.overrides) s += " " + cmakeQuote(t);
            s += ")\n  if(TARGET \"${_t}\")\n    list(APPEND _cmp_targets \"${_t}\")\n  else()\n"
                 "    list(APPEND _cmp_missing \"${_t}\")\n  endif()\nendforeach()\n";
            s += "set(_cmp_how \"targets override\")\n";
        } else {
            s += std::format("foreach(_t IN LISTS _cmp_all)\n  if(NOT _cmp_targets AND (_t STREQUAL {} OR _t MATCHES {}))\n"
                             "    set(_cmp_targets \"${{_t}}\")\n  endif()\nendforeach()\n",
                             cmakeQuote(p.selector), cmakeQuote("::" + regexEscape(p.selector) + "$"));
            s += std::format("if(NOT _cmp_targets)\n  set(_cmp_missing {})\nendif()\n", cmakeQuote(p.selector));
            s += "set(_cmp_how \"selector\")\n";
        }
        s += std::format("if(_cmp_targets AND NOT _cmp_missing)\n  target_link_libraries({} PRIVATE ${{_cmp_targets}})\n"
                         "  set(_cmp_done TRUE)\nendif()\n",
                         probe);
    } else {
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            std::vector<std::string> targets;
            std::string finds, uses;
            for (const auto& c : blocks[b]) {
                auto lower = c.substr(0, c.find('('));
                std::ranges::transform(lower, lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                const std::string r = rewriteCommand(c, probe, targets);
                if (r.empty()) continue;
                (std::string_view(trim(lower)).starts_with("target_") ? uses : finds) += "  " + r + "\n";
            }
            if (uses.empty()) continue;  // nothing to consume in this block
            s += std::format("# usage block {}\nif(NOT _cmp_done)\n{}  set(_cmp_ok TRUE)\n", b + 1, finds);
            if (!targets.empty()) {
                s += "  foreach(_t IN ITEMS";
                for (const auto& t : targets) s += " " + t;
                s += ")\n    if(NOT TARGET \"${_t}\")\n      set(_cmp_ok FALSE)\n"
                     "      list(APPEND _cmp_missing \"${_t}\")\n    endif()\n  endforeach()\n";
            }
            std::string tlist;
            for (const auto& t : targets) tlist += (tlist.empty() ? "" : ";") + t;
            s += std::format("  if(_cmp_ok)\n{}    set(_cmp_done TRUE)\n    set(_cmp_how \"usage block {}\")\n"
                             "    set(_cmp_targets \"{}\")\n  endif()\nendif()\n",
                             [&] {
                                 std::string u;
                                 std::istringstream in(uses);
                                 std::string l;
                                 while (std::getline(in, l)) u += "  " + l + "\n";
                                 return u;
                             }(),
                             b + 1, tlist);
        }
        // Fallback: every library target of the port's config packages.
        s += "if(NOT _cmp_done)\n";
        for (const auto& pkg : configPkgs) s += std::format("  find_package({} CONFIG QUIET)\n", pkg);
        s += "  get_directory_property(_cmp_all IMPORTED_TARGETS)\n  set(_cmp_pick \"\")\n"
             "  foreach(_t IN LISTS _cmp_all)\n    get_target_property(_ty \"${_t}\" TYPE)\n"
             "    get_target_property(_dep \"${_t}\" DEPRECATION)\n"
             "    if(_ty MATCHES \"^(STATIC|SHARED|UNKNOWN|INTERFACE|OBJECT)_LIBRARY$\" AND NOT _dep\n"
             "       AND NOT _t MATCHES \"([mM]ain)$\" AND NOT _t MATCHES \"-private$\"\n"
             "       AND NOT _t MATCHES \"^unofficial::.*::internal\")\n"
             "      list(APPEND _cmp_pick \"${_t}\")\n    endif()\n  endforeach()\n"
             "  if(_cmp_pick)\n";
        s += std::format("    target_link_libraries({} PRIVATE ${{_cmp_pick}})\n", probe);
        s += "    set(_cmp_done TRUE)\n    set(_cmp_how \"config packages\")\n    set(_cmp_targets \"${_cmp_pick}\")\n"
             "    set(_cmp_missing \"\")\n  endif()\nendif()\n";
        s += "if(NOT DEFINED _cmp_all)\n  get_directory_property(_cmp_all IMPORTED_TARGETS)\nendif()\n";
    }
    s += std::format("file(GENERATE OUTPUT \"${{CMAKE_BINARY_DIR}}/dlls-{}-$<CONFIG>.txt\" CONTENT "
                     "\"$<JOIN:$<TARGET_RUNTIME_DLLS:{}>,\\n>\")\n",
                     i, probe);
    s += std::format("file(WRITE \"${{CMAKE_BINARY_DIR}}/result-{}.txt\" "
                     "\"done=${{_cmp_done}}\\nhow=${{_cmp_how}}\\ntargets=${{_cmp_targets}}\\nmissing=${{_cmp_missing}}\\n"
                     "available=${{_cmp_all}}\\nblocks={}\\n\")\n",
                     i, blocks.size());
    return s;
}

std::map<std::string, std::string> readKeyValues(const fs::path& f) {
    std::map<std::string, std::string> out;
    auto text = platform::readFile(f);
    if (!text) return out;
    std::istringstream in(*text);
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) out[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}

std::vector<std::string> cmakeList(std::string_view s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < s.size()) {
        auto end = s.find(';', start);
        if (end == std::string_view::npos) end = s.size();
        if (end > start) out.emplace_back(s.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

diag::Result<fs::path> findCMake(const fs::path& vcpkgExe) {
    if (auto p = platform::findOnPath("cmake")) return *p;
    // vcpkg downloads its own CMake (Doc 9 §9.6 step 3).
    platform::ProcessSpec spec;
    spec.exe = vcpkgExe;
    spec.args = {"fetch", "cmake"};
    spec.captureOutput = true;
    if (auto r = platform::runProcess(spec); r && r->exitCode == 0) {
        std::istringstream in(r->output);
        std::string line, last;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) last = line;
        }
        if (!last.empty() && platform::statFile(platform::fromUtf8(last)).exists) return platform::fromUtf8(last);
    }
    auto e = diag::makeError("E3113", "cmake was not found (needed once to read package usage)");
    e.withHelp("install CMake >= 3.21 and put it on PATH, or let 'vcpkg fetch cmake' download it");
    return std::unexpected(std::move(e));
}

struct TargetFlags {
    std::vector<std::string> includes, defines, compileTokens, linkFlags, libraries;
};

diag::Result<std::map<std::string, std::map<std::string, TargetFlags>>> readCodemodel(const fs::path& build) {
    const fs::path reply = build / ".cmake" / "api" / "v1" / "reply";
    std::error_code ec;
    fs::path index;
    for (fs::directory_iterator it(reply, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = platform::toUtf8(it->path().filename());
        if (name.starts_with("index-") && name.ends_with(".json") && (index.empty() || it->path() > index))
            index = it->path();
    }
    if (index.empty()) return diag::fail("E3112", "the CMake probe produced no File API reply");
    auto readJson = [&](const fs::path& p) -> diag::Result<json::Value> {
        auto text = platform::readFile(p);
        if (!text) return std::unexpected(text.error());
        return json::parse(*text);
    };
    auto idx = readJson(index);
    if (!idx) return std::unexpected(idx.error());
    const json::Value* cm = idx->get("reply") ? idx->get("reply")->get("codemodel-v2") : nullptr;
    if (!cm || cm->str("jsonFile").empty()) return diag::fail("E3112", "the File API reply has no codemodel-v2");
    auto model = readJson(reply / platform::fromUtf8(cm->str("jsonFile")));
    if (!model) return std::unexpected(model.error());

    std::map<std::string, std::map<std::string, TargetFlags>> out;  // config -> target -> flags
    for (const auto& cfg : model->get("configurations") ? model->get("configurations")->items()
                                                        : std::vector<json::Value>{}) {
        const std::string cfgName(cfg.str("name"));
        for (const auto& t : cfg.get("targets") ? cfg.get("targets")->items() : std::vector<json::Value>{}) {
            auto tj = readJson(reply / platform::fromUtf8(t.str("jsonFile")));
            if (!tj) return std::unexpected(tj.error());
            TargetFlags f;
            if (const auto* groups = tj->get("compileGroups"))
                for (const auto& g : groups->items()) {
                    for (const auto& inc : g.get("includes") ? g.get("includes")->items() : std::vector<json::Value>{})
                        f.includes.emplace_back(inc.str("path"));
                    for (const auto& d : g.get("defines") ? g.get("defines")->items() : std::vector<json::Value>{})
                        f.defines.emplace_back(d.str("define"));
                    for (const auto& fr : g.get("compileCommandFragments") ? g.get("compileCommandFragments")->items()
                                                                           : std::vector<json::Value>{})
                        for (auto& tok : splitFragment(fr.str("fragment"))) f.compileTokens.push_back(std::move(tok));
                    break;  // one source file, one group
                }
            if (const auto* link = tj->get("link"))
                for (const auto& fr : link->get("commandFragments") ? link->get("commandFragments")->items()
                                                                    : std::vector<json::Value>{}) {
                    const std::string_view role = fr.str("role");
                    for (auto& tok : splitFragment(fr.str("fragment")))
                        (role == "libraries" ? f.libraries : f.linkFlags).push_back(std::move(tok));
                }
            out[cfgName][std::string(t.str("name"))] = std::move(f);
        }
    }
    return out;
}

PackageUsage subtract(const TargetFlags& f, const TargetFlags& base, const std::vector<std::string>& dlls) {
    PackageUsage u;
    auto in = [](const std::vector<std::string>& v, const std::string& x) { return std::ranges::contains(v, x); };
    u.includes = f.includes;
    for (const auto& d : f.defines)
        if (!in(base.defines, d)) u.defines.push_back(d);
    for (const auto& t : f.compileTokens) {
        // The project chooses its own language standard (Doc 8).
        if (t.starts_with("-std=") || t.starts_with("/std:") || t.starts_with("-std:")) continue;
        if (!in(base.compileTokens, t)) u.compileOptions.push_back(t);
    }
    for (const auto& t : f.linkFlags)
        if (!in(base.linkFlags, t)) u.linkItems.push_back(t);
    // Libraries are never subtracted, except the default set the baseline
    // links too (CMake+ links it by default, Doc 8 §8.4).
    for (const auto& t : f.libraries)
        if (!in(base.libraries, t)) u.linkItems.push_back(t);
    u.runtimeDlls = dlls;
    return u;
}

}  // namespace

diag::Result<PackageSet> resolvePackages(const ProbeRequest& req) {
    const manifest::Manifest& m = *req.manifest;
    PackageSet set;
    set.releaseOnly = m.vcpkg && m.vcpkg->releaseInDebug && m.vcpkg->releaseInDebug->value;
    for (const auto& d : m.dependencies)
        if (d.releaseInDebug && d.releaseInDebug->value) set.releaseInDebug.push_back(d.name.value);

    const fs::path instRoot = installRoot(req.root);
    const fs::path instDir = req.install.installedDir;
    set.debugBinDir = platform::toUtf8(instDir / "debug" / "bin");
    set.releaseBinDir = platform::toUtf8(instDir / "bin");
    auto depOf = [&](const std::string& port) -> const manifest::Dependency* {
        for (const auto& d : m.dependencies)
            if (d.name.value == port) return &d;
        return nullptr;
    };

    std::vector<RefPlan> plans;
    for (const auto& ref : req.refs) {
        const auto pr = manifest::parsePackageRef(ref);
        const manifest::Dependency* dep = depOf(pr.port);
        if (dep && dep->manual) {
            ResolvedRef r;
            r.ref = ref;
            r.port = pr.port;
            r.how = "manual";
            const auto& mu = *dep->manual;
            auto abs = [&](const std::string& rel) { return platform::toUtf8(instDir / platform::fromUtf8(rel)); };
            for (auto* u : {&r.debug, &r.release}) {
                for (const auto& i : mu.includes) u->includes.push_back(abs(i.value));
                for (const auto& d : mu.defines) u->defines.push_back(d.value);
                for (const auto& l : (u == &r.debug ? mu.libsDebug : mu.libsRelease)) u->linkItems.push_back(abs(l.value));
                for (const auto& l : mu.libs) u->linkItems.push_back(abs(l.value));
            }
            set.refs.push_back(std::move(r));
            continue;
        }
        // A package that ships CPS is read directly (Doc 9 §9.6 step 2).
        if (auto files = cpsFiles(instRoot, pr.port, req.install.triplet); !files.empty()) {
            fs::path file = files.front();
            for (const auto& f : files)
                if (fp::asciiLower(platform::toUtf8(f.stem())) == pr.port) file = f;
            std::vector<std::string> comps;
            if (!pr.target.empty()) comps.push_back(pr.target);
            else if (dep)
                for (const auto& t : dep->targets) {
                    const auto c = t.value.rfind(':');
                    comps.push_back(c == std::string::npos ? t.value : t.value.substr(c + 1));
                }
            auto r = resolveCps(file, comps, req.tool.system == "windows");
            if (r) {
                r->ref = ref;
                r->port = pr.port;
                set.refs.push_back(std::move(*r));
                continue;
            }
            // Fall back to the probe; CPS coverage is young and files can be wrong.
            diag::verbose("{}: CPS not usable, using the CMake probe: {}", pr.port, r.error().message);
        }
        RefPlan p;
        p.ref = ref;
        p.port = pr.port;
        p.selector = pr.target;
        if (dep && pr.target.empty())
            for (const auto& t : dep->targets) p.overrides.push_back(t.value);
        plans.push_back(std::move(p));
    }

    if (!plans.empty()) {
        // Generate the probe project; its text plus the installed ABI hashes key the cache.
        std::string top = "cmake_minimum_required(VERSION 3.21)\nproject(cmakeplus_probe LANGUAGES C CXX)\n"
                          "add_executable(p_baseline probe.cpp)\n";
        std::vector<std::string> subs;
        for (std::size_t i = 0; i < plans.size(); ++i) {
            subs.push_back(probeSubdir(plans[i], i, instDir, configPackages(instRoot, plans[i].port, req.install.triplet)));
            top += std::format("add_subdirectory(r{})\n", i);
        }
        auto cmake = findCMake(req.install.vcpkgExe);
        if (!cmake) return std::unexpected(cmake.error());

        fp::Hasher h;
        h.field("probe", static_cast<std::uint64_t>(kProbeVersion));
        h.field("top", top);
        for (const auto& s : subs) h.field("sub", s);
        h.field("triplet", req.install.triplet);
        h.field("deps", req.install.depsHash);
        for (const auto& port : installedPorts(instRoot, req.install.triplet))
            if (auto abi = platform::readFile(instDir / "share" / port / "vcpkg_abi_info.txt")) h.field(port, *abi);
        h.field("cmake", platform::toUtf8(*cmake));
        h.field("cc", req.tool.cc);
        h.field("cxx", req.tool.cxx);
        const std::string setHash = h.finish().hexPrefix(16);
        const fs::path probeDir = req.root / ".cmakeplus" / "probe" / setHash;
        const fs::path cacheFile = probeDir / "result.txt";

        std::optional<PackageSet> cached;
        if (auto text = platform::readFile(cacheFile)) cached = deserialize(*text);
        if (cached) {
            for (auto& r : cached->refs) set.refs.push_back(std::move(r));
        } else {
            std::error_code ec;
            fs::remove_all(probeDir, ec);
            for (std::size_t i = 0; i < subs.size(); ++i) {
                fs::create_directories(probeDir / std::format("r{}", i), ec);
                if (auto w = platform::atomicWrite(probeDir / std::format("r{}", i) / "CMakeLists.txt", subs[i]); !w)
                    return std::unexpected(w.error());
            }
            (void)platform::atomicWrite(probeDir / "CMakeLists.txt", top);
            (void)platform::atomicWrite(probeDir / "probe.cpp", "int main() { return 0; }\n");
            const fs::path build = probeDir / "build";
            fs::create_directories(build / ".cmake" / "api" / "v1" / "query", ec);
            (void)platform::atomicWrite(build / ".cmake" / "api" / "v1" / "query" / "codemodel-v2", "");

            const fs::path vcpkgRoot = req.install.vcpkgExe.parent_path();
            platform::ProcessSpec spec;
            spec.exe = *cmake;
            spec.args = {"-S", platform::toUtf8(probeDir), "-B", platform::toUtf8(build), "-G", "Ninja Multi-Config",
                         "-DCMAKE_CONFIGURATION_TYPES=Debug;Release",
                         "-DCMAKE_TOOLCHAIN_FILE=" +
                             platform::toUtf8(vcpkgRoot / "scripts" / "buildsystems" / "vcpkg.cmake"),
                         "-DVCPKG_TARGET_TRIPLET=" + req.install.triplet,
                         "-DVCPKG_INSTALLED_DIR=" + platform::toUtf8(instRoot), "-DVCPKG_MANIFEST_MODE=OFF",
                         "-DVCPKG_MANIFEST_INSTALL=OFF", "-DVCPKG_APPLOCAL_DEPS=OFF",
                         "-DCMAKE_MAKE_PROGRAM=" + platform::toUtf8(req.ninja)};
            if (!req.tool.cc.empty()) spec.args.push_back("-DCMAKE_C_COMPILER=" + req.tool.cc);
            if (!req.tool.cxx.empty()) spec.args.push_back("-DCMAKE_CXX_COMPILER=" + req.tool.cxx);
            spec.captureOutput = true;
            if (!req.toolEnv.empty()) {
                platform::Environment env = platform::currentEnvironment();
                for (const auto& [k, v] : req.toolEnv) {
                    auto it = std::ranges::find_if(env, [&](const platform::EnvVar& e) { return e.first == k; });
                    if (it != env.end()) it->second = v;
                    else env.emplace_back(k, v);
                }
                std::ranges::sort(env);
                spec.env = std::move(env);
            }
            auto r = platform::runProcess(spec);
            if (!r) return std::unexpected(r.error());
            (void)platform::atomicWrite(probeDir / "configure.log", r->output);
            if (r->exitCode != 0) {
                auto e = diag::makeError("E3112", "the CMake probe that reads package usage failed");
                e.withNote(r->output.size() > 4000 ? "..." + r->output.substr(r->output.size() - 4000) : r->output);
                e.withNote(std::format("probe project: {}", platform::toUtf8(probeDir / "CMakeLists.txt")));
                e.withHelp("add a manual = {...} entry for the package that fails");
                return std::unexpected(std::move(e));
            }
            auto cm = readCodemodel(build);
            if (!cm) return std::unexpected(cm.error());

            std::vector<ResolvedRef> resolved;
            for (std::size_t i = 0; i < plans.size(); ++i) {
                const auto& p = plans[i];
                auto kv = readKeyValues(build / std::format("result-{}.txt", i));
                const auto missing = cmakeList(kv["missing"]);
                const auto available = cmakeList(kv["available"]);
                const manifest::Dependency* dep = depOf(p.port);
                std::string availText;
                for (const auto& a : available) availText += (availText.empty() ? "" : ", ") + a;
                if (availText.empty()) availText = "(none)";
                if (kv["done"] != "TRUE" && (!p.overrides.empty() || !p.selector.empty())) {
                    auto e = diag::makeError(
                        "E3110", std::format("package '{}' does not export CMake target '{}'; available: {}", p.port,
                                             missing.empty() ? p.selector : missing.front(), availText));
                    if (dep) e.withLoc(dep->name.loc);
                    e.withHelp(std::format("set targets = [...] in [dependencies.{}], or reference one of the "
                                           "available targets as \"{}::<name>\"",
                                           p.port, p.port));
                    return std::unexpected(std::move(e));
                }
                if (kv["done"] != "TRUE") {
                    std::string miss;
                    for (const auto& x : missing) miss += (miss.empty() ? "" : ", ") + x;
                    auto e = diag::makeError(
                        "E3111", std::format("package '{}': none of the {} alternatives in share/{}/usage resolved, and it "
                                             "installed no usable CMake config package",
                                             p.port, kv["blocks"], p.port));
                    if (!miss.empty()) e.withNote("missing targets: " + miss);
                    e.withNote("imported targets seen: " + availText);
                    if (dep) e.withLoc(dep->name.loc);
                    e.withHelp(std::format("set targets = [...] or manual = {{...}} in [dependencies.{}]", p.port));
                    return std::unexpected(std::move(e));
                }
                ResolvedRef rr;
                rr.ref = p.ref;
                rr.port = p.port;
                rr.how = kv["how"];
                rr.cmakeTargets = cmakeList(kv["targets"]);
                const std::string probe = std::format("p_{}", i);
                for (const auto& [cfg, var] : {std::pair{"Debug", &rr.debug}, std::pair{"Release", &rr.release}}) {
                    auto c = cm->find(cfg);
                    if (c == cm->end() || !c->second.contains(probe) || !c->second.contains("p_baseline"))
                        return diag::fail("E3112", std::format("the probe reply has no target {} for {}", probe, cfg));
                    std::vector<std::string> dlls;
                    if (auto t = platform::readFile(build / std::format("dlls-{}-{}.txt", i, cfg))) {
                        std::istringstream in(*t);
                        std::string l;
                        while (std::getline(in, l))
                            if (!l.empty()) dlls.push_back(l);
                    }
                    *var = subtract(c->second.at(probe), c->second.at("p_baseline"), dlls);
                }
                resolved.push_back(std::move(rr));
            }
            PackageSet probeSet;
            probeSet.refs = resolved;
            (void)platform::atomicWrite(cacheFile, serialize(probeSet));
            for (auto& r : resolved) set.refs.push_back(std::move(r));
        }
    }
    std::ranges::sort(set.refs, {}, &ResolvedRef::ref);
    fp::Hasher k;
    k.field("pkgs", serialize(set));
    k.field("release-only", static_cast<std::uint64_t>(set.releaseOnly));
    for (const auto& p : set.releaseInDebug) k.field("rid", p);
    k.field("bin-debug", set.debugBinDir);
    k.field("bin-release", set.releaseBinDir);
    set.key = k.finish();
    return set;
}

}  // namespace cmakeplus::pkg
