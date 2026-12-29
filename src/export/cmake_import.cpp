#include <windhover/export/cmake_import.hpp>

#include <windhover/fp/glob.hpp>
#include <windhover/model/modules.hpp>
#include <windhover/pkg/probe.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <cctype>
#include <deque>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <functional>
#include <optional>
#include <system_error>

namespace windhover::exporter {

namespace fs = std::filesystem;
namespace fa = pkg::fileapi;

namespace {

// ---------------------------------------------------------------- helpers

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void addUnique(std::vector<std::string>& v, const std::string& x) {
    if (!std::ranges::contains(v, x)) v.push_back(x);
}

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

// A C or C++ standard as CMake writes it ("98", "11") as a year, so they compare.
int standardYear(const std::string& s) {
    static const std::map<std::string, int> kDrafts{{"0x", 2011}, {"1x", 2011}, {"1y", 2014}, {"1z", 2017},
                                                    {"2a", 2020}, {"2b", 2023}, {"2x", 2023}, {"2c", 2026}};
    if (auto it = kDrafts.find(s); it != kDrafts.end()) return it->second;
    const int v = std::stoi(s);
    return v >= 1990 ? v : v >= 89 ? 1900 + v : 2000 + v;
}

std::string tomlString(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04X}", static_cast<int>(c));
                else out += c;
        }
    }
    return out + "\"";
}

std::string tomlList(const std::vector<std::string>& v) {
    std::string out = "[";
    for (std::size_t i = 0; i < v.size(); ++i) out += (i ? ", " : "") + tomlString(v[i]);
    return out + "]";
}

// Items that reach a target through target_link_libraries() came from
// another target's usage requirements; everything else is the target's own.
bool isInherited(const fa::Origin& o) {
    return o.command == "target_link_libraries" || o.command == "link_libraries";
}

// "libx.so.1.2" -> "libx.so", "libx.1.2.dylib" -> "libx.dylib": link lines name
// the versioned file, the File API lists the plain one.
std::string withoutSoVersion(std::string p) {
    if (const auto so = p.rfind(".so."); so != std::string::npos && p.find('/', so) == std::string::npos) return p.substr(0, so + 3);
    if (!p.ends_with(".dylib")) return p;
    std::string stem = p.substr(0, p.size() - 6);
    while (true) {
        const auto dot = stem.rfind('.');
        if (dot == std::string::npos || dot + 1 == stem.size() || stem.find_first_not_of("0123456789", dot + 1) != std::string::npos)
            return stem + ".dylib";
        stem.resize(dot);
    }
}

// Whether a folder of the CMake build tree holds generated headers now.
bool hasHeaders(const fs::path& dir) {
    static const std::set<std::string> kExt{".h", ".hh", ".hpp", ".hxx", ".inc", ".inl", ".ipp"};
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = platform::toUtf8(it->path().filename());
        if (it->is_directory(ec) && (name == "CMakeFiles" || name.starts_with(".") || name == "_deps")) it.disable_recursion_pending();
        else if (kExt.contains(platform::toUtf8(it->path().extension()))) return true;
    }
    return false;
}

// The names ending in "_EXPORTS" that files under `dirs` mention. A bare
// "_EXPORTS" stands for names pasted together by a macro.
std::set<std::string> exportsNames(const std::vector<fs::path>& dirs) {
    constexpr std::string_view kSuffix = "_EXPORTS";
    const auto isWord = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    std::set<std::string> out;
    for (const auto& dir : dirs) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
             it.increment(ec)) {
            const std::string name = platform::toUtf8(it->path().filename());
            if (it->is_directory(ec)) {
                if (name == "CMakeFiles" || name.starts_with(".")) it.disable_recursion_pending();
                continue;
            }
            // C and C++ files, headers without an extension, and .inc, .inl, .ipp, .tpp, .def, .in...
            const std::string ext = lower(platform::toUtf8(it->path().extension()));
            if (ext.size() > 1 && std::string_view("chitmd").find(ext[1]) == std::string_view::npos) continue;
            if (ext == ".toml" || ext == ".txt" || ext == ".md" || ext == ".cmake") continue;
            const auto text = platform::readFile(it->path());
            if (!text) continue;
            for (auto at = text->find(kSuffix); at != std::string::npos; at = text->find(kSuffix, at + kSuffix.size())) {
                auto from = at;
                while (from > 0 && isWord((*text)[from - 1])) --from;
                if (const auto to = at + kSuffix.size(); to >= text->size() || !isWord((*text)[to])) out.insert(text->substr(from, to - from));
            }
        }
    }
    return out;
}

// The ports that installed each file of a vcpkg installed tree, from
// <installed>/vcpkg/info/<port>_<version>_<triplet>.list.
class VcpkgOwners {
public:
    explicit VcpkgOwners(fs::path installed) : installed_(std::move(installed)) {
        if (installed_.empty()) return;
        std::error_code ec;
        for (fs::directory_iterator it(installed_ / "vcpkg" / "info", ec), end; !ec && it != end; it.increment(ec)) {
            const std::string file = platform::toUtf8(it->path().filename());
            if (!file.ends_with(".list")) continue;
            const std::string port = file.substr(0, file.find('_'));
            auto text = platform::readFile(it->path());
            if (!text) continue;
            std::istringstream in(*text);
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                while (!line.empty() && line.back() == '/') line.pop_back();
                if (!line.empty()) owner_[lower(line)] = port;
            }
        }
    }
    [[nodiscard]] bool known() const { return !installed_.empty(); }
    // "" when `path` is not in the installed tree; "?" when it is, but no port lists it.
    [[nodiscard]] std::string portOf(const fs::path& path) const {
        if (installed_.empty()) return "";
        const fs::path rel = path.lexically_normal().lexically_relative(installed_);
        const std::string r = rel.generic_string();
        if (r.empty() || r.starts_with("..")) return "";
        if (auto it = owner_.find(lower(r)); it != owner_.end()) return it->second;
        return "?";
    }
    [[nodiscard]] bool contains(const fs::path& path) const { return !portOf(path).empty(); }

private:
    fs::path installed_;
    std::map<std::string, std::string> owner_;  // lower-case "triplet/..." -> port
};

fs::path findVcpkgInstalled(const fa::Codemodel& cm) {
    if (auto it = cm.cache.find("VCPKG_INSTALLED_DIR"); it != cm.cache.end() && !it->second.empty())
        return platform::fromUtf8(it->second);
    // Fall back to the first include or library path inside a vcpkg_installed folder.
    for (const auto& c : cm.configurations)
        for (const auto& t : c.targets)
            for (const auto& g : t.compileGroups)
                for (const auto& i : g.includes)
                    if (auto pos = i.value.find("/vcpkg_installed/"); pos != std::string::npos)
                        return platform::fromUtf8(i.value.substr(0, pos + 16));
    return {};
}

// CMake package names commonly found with find_package(), and their vcpkg
// ports, for packages that were not found inside a vcpkg tree (Doc 10 §10.12).
const std::map<std::string, std::string>& portHints() {
    static const std::map<std::string, std::string> kHints{
        {"absl", "abseil"},           {"benchmark", "benchmark"},     {"boost", "boost"},
        {"bzip2", "bzip2"},           {"catch2", "catch2"},           {"cli11", "cli11"},
        {"curl", "curl"},             {"doctest", "doctest"},         {"eigen3", "eigen3"},
        {"expat", "expat"},           {"flatbuffers", "flatbuffers"}, {"fmt", "fmt"},
        {"freetype", "freetype"},     {"gflags", "gflags"},           {"glew", "glew"},
        {"glfw3", "glfw3"},           {"glm", "glm"},                 {"glog", "glog"},
        {"gtest", "gtest"},           {"harfbuzz", "harfbuzz"},       {"jpeg", "libjpeg-turbo"},
        {"libxml2", "libxml2"},       {"lz4", "lz4"},                 {"magic_enum", "magic-enum"},
        {"microsoft.gsl", "ms-gsl"},  {"nlohmann_json", "nlohmann-json"}, {"openal", "openal-soft"},
        {"opencv", "opencv"},         {"openssl", "openssl"},         {"png", "libpng"},
        {"protobuf", "protobuf"},     {"pugixml", "pugixml"},         {"qt5", "qt5-base"},
        {"qt6", "qtbase"},            {"range-v3", "range-v3"},       {"rapidjson", "rapidjson"},
        {"sdl2", "sdl2"},             {"sfml", "sfml"},               {"spdlog", "spdlog"},
        {"sqlite3", "sqlite3"},       {"tbb", "tbb"},                 {"tiff", "tiff"},
        {"tinyxml2", "tinyxml2"},     {"utf8cpp", "utfcpp"},          {"vulkan", "vulkan"},
        {"yaml-cpp", "yaml-cpp"},     {"zlib", "zlib"},               {"zstd", "zstd"},
        {"gsl", "ms-gsl"},            {"lua", "lua"},                 {"imgui", "imgui"},
    };
    return kHints;
}

// Packages the configure step looked for: Find<Name>.cmake modules and
// <Name>Config.cmake / <name>-config.cmake files.
struct FoundPackage {
    std::string name;
    std::string configFile;  // absolute, for config packages
};

std::vector<FoundPackage> foundPackages(const fa::Codemodel& cm) {
    std::vector<FoundPackage> out;
    auto add = [&](std::string name, std::string file) {
        for (const auto& p : out)
            if (lower(p.name) == lower(name)) return;
        out.push_back({std::move(name), std::move(file)});
    };
    for (const auto& f : cm.cmakeFiles) {
        if (f.isGenerated) continue;
        const std::string file = platform::toUtf8(platform::fromUtf8(f.path).filename());
        if (file.starts_with("Find") && file.ends_with(".cmake")) {
            const std::string name = file.substr(4, file.size() - 10);
            if (name == "PackageHandleStandardArgs" || name == "PackageMessage" || name.empty()) continue;
            add(name, "");
        } else if (!f.isCMake && file.ends_with(".cmake")) {
            std::string stem = file.substr(0, file.size() - 6);
            if (stem.ends_with("-config")) stem.resize(stem.size() - 7);
            else if (stem.ends_with("Config") && stem.size() > 6) stem.resize(stem.size() - 6);
            else continue;
            if (stem.ends_with("Version") || stem.ends_with("-version") || stem.empty()) continue;
            add(stem, f.path);
        }
    }
    return out;
}

// ---------------------------------------------------------------- per-config analysis

struct TargetData {
    std::string cmakeName, name, type;  // name: Windhover name; type: File API type
    std::vector<std::string> deps;      // Windhover names of every dependency the reply lists
    std::vector<std::string> objectDeps;  // those of them whose object files go into this target
    // Lists, keyed by kind: "includes", "defines", "compile_options"
    std::map<std::string, std::vector<std::string>> own, inherited;
    std::vector<std::string> sources, generated, outside;
    std::vector<std::string> buildIncludes, emptyBuildIncludes;  // with headers now; without
    std::set<std::string> linked;  // Windhover names of the project's libraries on the link line
    std::vector<std::string> linkLibraries, linkOptions, ports, unknownLinks;
    bool packageIncludes = false;
    bool windowsSubsystem = false;
    bool groupsDiffer = false;
    bool pch = false;
    std::string pchHeader;  // for C++
    bool importStd = false, importStdCompat = false;
    bool gnuC = false;  // C sources compiled as GNU C or without a -std flag
    std::string cxxStd, cStd, outputName;
};

// The target CMake makes up to compile the standard library's modules.
bool isStdModuleTarget(std::string_view nameOrId) { return nameOrId.starts_with("@cmake_cxx_std@") || nameOrId.starts_with("__cmake_cxx"); }

// The manifest lists of one target in one configuration.
using Lists = std::map<std::string, std::vector<std::string>>;

class Importer {
public:
    Importer(const fa::Codemodel& cm, const CmakeImportOptions& opts)
        : cm_(cm), opts_(opts), root_(opts.root.empty() ? cm.sourceDir : opts.root), owners_(findVcpkgInstalled(cm)) {}

    CmakeImport run();

private:
    std::string relSource(const std::string& p, bool* inBuild = nullptr, bool* outside = nullptr) const;
    TargetData analyze(const fa::Target& t, const std::string& config, const std::map<std::string, std::string>& artifacts,
                       const std::map<std::string, std::string>& idToName);
    std::map<std::string, Lists> resolveConfig(const fa::Configuration& c);
    bool isUnusedExportsDefine(const fa::Target& t, const std::string& define) const;
    void noteFlag(const std::string& config, const std::string& flag);
    // todo: something is missing until a person acts. note: it works as it is, but is good to know.
    void todo(std::string target, std::string text) { todos_[std::move(target)].push_back(std::move(text)); }
    void note(std::string target, std::string text) { notes_[std::move(target)].push_back(std::move(text)); }

    const fa::Codemodel& cm_;
    const CmakeImportOptions& opts_;
    const fs::path root_;  // the manifest's folder
    VcpkgOwners owners_;
    std::map<std::string, std::vector<std::string>> todos_, notes_;  // "" = project-wide
    std::set<std::string> optimized_, max_, debugInfo_;      // configurations compiled with -O.., -O3, -g
    bool permissiveOff_ = false;                             // anything compiled with /permissive-
    std::map<std::string, TargetData> first_;                // per target, from the first configuration
    std::set<std::string> ports_;
    fp::DirListings listings_;                            // of the source tree, for the globs of all targets
    mutable std::optional<std::set<std::string>> exportsNames_;
};

// CMake defines <target>_EXPORTS for every shared library. Most code for Linux
// never reads it, and without it a static library of the same sources
// compiles them with the same command, which Windhover then runs only once.
bool Importer::isUnusedExportsDefine(const fa::Target& t, const std::string& define) const {
    std::string name = t.name;
    std::ranges::replace_if(name, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '_'; }, '_');
    if (define != name + "_EXPORTS" && define != "_" + name + "_EXPORTS") return false;
    for (const auto& s : t.sources) {
        bool outside = false;
        relSource(s.path, nullptr, &outside);
        if (outside) return false;  // not searched
    }
    if (!exportsNames_) exportsNames_ = exportsNames({cm_.sourceDir, cm_.buildDir});
    return !exportsNames_->contains(define) && !exportsNames_->contains("_EXPORTS");
}

std::string Importer::relSource(const std::string& p, bool* inBuild, bool* outside) const {
    fs::path path = platform::fromUtf8(p);
    if (path.is_relative()) path = cm_.sourceDir / path;
    path = path.lexically_normal();
    const auto underDir = [&](const fs::path& dir) -> std::optional<std::string> {
        if (dir.empty()) return std::nullopt;
        const std::string r = path.lexically_relative(dir.lexically_normal()).generic_string();
        if (r.empty() || r.starts_with("..")) return std::nullopt;
        return r;
    };
    const auto inSource = underDir(root_);
    const auto inBuildDir = underDir(cm_.buildDir);
    if (inBuildDir && (!inSource || inBuildDir->size() < inSource->size())) {
        if (inBuild) *inBuild = true;
        return inSource.value_or(path.generic_string());
    }
    if (inSource) return *inSource == "" ? "." : *inSource;
    if (outside) *outside = true;
    return path.generic_string();
}

// /O2 and -O2 are the same to cl and clang-cl.
std::string dashed(std::string x) {
    if (x.starts_with("/")) x[0] = '-';
    return x;
}

void Importer::noteFlag(const std::string& config, const std::string& flag) {
    if (const std::string x = dashed(flag); x.starts_with("-O") && x != "-O0" && x != "-Od") {
        optimized_.insert(config);
        if (x == "-O3") max_.insert(config);
    } else if ((x.starts_with("-g") && x != "-g0") || x == "-Zi" || x == "-ZI" || x == "-Z7") {
        debugInfo_.insert(config);
    } else if (x == "-permissive-") {
        permissiveOff_ = true;
    }
}

// output_name; empty when the file is named after the target.
std::string outputNameOf(const fa::Target& t) {
    if (t.artifacts.empty() || (t.type != "EXECUTABLE" && t.type != "STATIC_LIBRARY" && t.type != "SHARED_LIBRARY" && t.type != "MODULE_LIBRARY"))
        return {};
    const fs::path file = platform::fromUtf8(t.artifacts.front()).filename();
    // A program has no extension outside Windows: "test.cbc" is its whole name.
    const bool whole = t.type == "EXECUTABLE" && file.extension() != ".exe";
    std::string stem = platform::toUtf8(whole ? file : file.stem());
    if (t.type != "EXECUTABLE" && stem != t.name && stem.starts_with("lib")) stem = stem.substr(3);
    return stem == windhoverTargetName(t.name) ? std::string() : stem;
}

TargetData Importer::analyze(const fa::Target& t, const std::string& config, const std::map<std::string, std::string>& artifacts,
                             const std::map<std::string, std::string>& idToName) {
    TargetData d;
    d.cmakeName = t.name;
    d.name = windhoverTargetName(t.name);
    d.type = t.type;
    d.pch = t.hasPrecompileHeaders;
    if (t.cxxPrecompileHeaders.size() == 1 && !t.cxxPrecompileHeaders.front().starts_with("<")) {
        bool outside = false;
        const std::string rel = relSource(t.cxxPrecompileHeaders.front(), nullptr, &outside);
        if (!outside) d.pchHeader = rel;
    }
    for (const auto& id : t.dependencies)
        if (auto it = idToName.find(id); it != idToName.end()) addUnique(d.deps, it->second);

    for (const auto& s : t.sources) {
        if (s.path.find("/cmake_pch.") != std::string::npos) continue;  // CMake's own, for target_precompile_headers()
        bool inBuild = false, outside = false;
        const std::string rel = relSource(s.path, &inBuild, &outside);
        if (s.compileGroup < 0) {
            // CMake lists the object files that a target takes from OBJECT libraries.
            const fs::path file = (root_ / platform::fromUtf8(rel)).lexically_normal();
            if (auto it = artifacts.find(file.generic_string()); it != artifacts.end())
                addUnique(d.objectDeps, windhoverTargetName(it->second));
            continue;
        }
        if (s.generated || inBuild) {
            addUnique(d.generated, rel);
            // Written by the configure step or an earlier CMake build: usable as it is.
            if (std::error_code ec; platform::fromUtf8(rel).is_relative() && fs::exists(root_ / platform::fromUtf8(rel), ec))
                addUnique(d.sources, rel);
        }
        else if (outside) addUnique(d.outside, rel);
        else addUnique(d.sources, rel);
    }

    // CMake lets every target with modules import std: look which ones do.
    if (std::ranges::any_of(t.dependencies, isStdModuleTarget))
        for (const auto& f : d.sources)
            if (const auto text = platform::readFile(root_ / platform::fromUtf8(f)))
                for (const auto& name : model::scanModuleUnit(*text).imports) {
                    if (name == "std") d.importStd = true;
                    if (name == "std.compat") d.importStdCompat = true;
                }

    // Compile groups: Windhover has one set of flags per target, so take the
    // union and note when groups of one language disagree.
    std::map<std::string, std::string> groupKey;  // language -> flags of its first group
    for (const auto& g : t.compileGroups) {
        std::string key;
        for (const auto& i : g.includes) key += "i" + i.value + '\n';
        for (const auto& x : g.defines) key += "d" + x.value + '\n';
        for (const auto& f : g.fragments)
            if (f.value.find("cmake_pch.") == std::string::npos) key += "f" + f.value + '\n';
        if (auto [it, fresh] = groupKey.emplace(g.language, key); !fresh && it->second != key) d.groupsDiffer = true;

        // CMAKE_<LANG>_FLAGS[_<CONFIG>] as the cache has them: CMake's defaults and the
        // user's own. What a project's CMakeLists.txt adds to them has no origin either.
        std::set<std::string> defaults;
        for (const std::string& k : {"CMAKE_" + g.language + "_FLAGS", "CMAKE_" + g.language + "_FLAGS_" + upper(config)})
            if (auto it = cm_.cache.find(k); it != cm_.cache.end())
                for (const auto& x : pkg::splitFragment(it->second)) defaults.insert(dashed(x));

        std::string standard = g.standard;
        bool strict = false;  // -std=c17, not -std=gnu17
        bool standardFlag = false;
        for (const auto& f : g.fragments) {
            if (f.origin.command.empty() && f.value.find("cmake_pch") != std::string::npos) {
                // Several headers: CMake's header that includes them all.
                if (d.pchHeader.empty() && g.language == "CXX")
                    for (const auto& tok : pkg::splitFragment(f.value))
                        if (tok.ends_with("cmake_pch.hxx")) {
                            const std::string file = tok.starts_with("/FI") || tok.starts_with("-FI") ? tok.substr(3) : tok;
                            if (platform::statFile(platform::fromUtf8(file)).exists) d.pchHeader = relSource(file);
                        }
                continue;
            }
            const auto toks = pkg::splitFragment(f.value);
            for (std::size_t i = 0; i < toks.size(); ++i) {
                const auto& tok = toks[i];
                noteFlag(config, tok);
                // On a Mac CMake names the processor and the SDK; Windhover has its own.
                // Several -arch make a universal binary, which it does not build by itself.
                if (f.origin.command.empty() && i + 1 < toks.size() &&
                    (tok == "-isysroot" || (tok == "-arch" && std::ranges::count(toks, "-arch") == 1))) {
                    ++i;
                    continue;
                }
                if (tok.starts_with("-std=") || tok.starts_with("/std:") || tok.starts_with("-std:")) {
                    standardFlag = true;
                    strict = tok.find("gnu") == std::string::npos;
                    if (standard.empty()) {
                        const auto digits = tok.find_first_of("0123456789");
                        if (digits != std::string::npos) standard = tok.substr(digits);
                    }
                    continue;
                }
                if (f.origin.command.empty()) {
                    const std::string x = dashed(tok);
                    // Settings that Windhover makes itself.
                    static const std::set<std::string> kOurs{"-g", "-Zi", "-ZI", "-Z7", "-MD", "-MDd", "-MT", "-MTd", "-GL",
                                                             "-DNDEBUG", "-fno-fat-lto-objects"};
                    if (defaults.contains(x) || kOurs.contains(x) || x.starts_with("-flto")) continue;
                    if (x.starts_with("-D") && x.size() > 2) {
                        addUnique(d.own["defines"], x.substr(2));
                        continue;
                    }
                }
                if (tok == "-fPIC" || tok == "-fpic" || tok == "-fPIE" || tok == "-fpie") continue;
                addUnique((isInherited(f.origin) ? d.inherited : d.own)["compile_options"], tok);
            }
        }
        if (g.language == "C" && !strict) d.gnuC = true;
        // Without a flag the compiler's default applied, also when the project
        // only asked for an older standard as a minimum (cxx_std_11).
        if (const auto& dflt = opts_.compilerCxxStandard; g.language == "CXX" && !standardFlag && !dflt.empty() &&
                                                          (standard.empty() || standardYear(dflt) > standardYear(standard)))
            standard = dflt;
        if (!standard.empty()) {
            if (g.language == "CXX" && (d.cxxStd.empty() || standardYear(standard) > standardYear(d.cxxStd)))
                d.cxxStd = standard;
            if (g.language == "C" && (d.cStd.empty() || standardYear(standard) > standardYear(d.cStd))) d.cStd = standard;
        }
        for (const auto& i : g.includes) {
            bool inBuild = false;
            const std::string rel = relSource(i.value, &inBuild);
            if (owners_.contains(platform::fromUtf8(i.value))) {
                d.packageIncludes = true;
                continue;
            }
            if (inBuild) {
                const bool usable = hasHeaders(platform::fromUtf8(i.value));
                addUnique(usable ? d.buildIncludes : d.emptyBuildIncludes, rel);
                if (!usable) continue;
            }
            addUnique((isInherited(i.origin) ? d.inherited : d.own)["includes"], rel);
        }
        for (const auto& x : g.defines) {
            // The rest without an origin is add_definitions() or DEFINE_SYMBOL (<target>_EXPORTS).
            if (x.origin.command.empty() && (x.value.starts_with("CMAKE_INTDIR") || isUnusedExportsDefine(t, x.value))) continue;
            addUnique((isInherited(x.origin) ? d.inherited : d.own)["defines"], x.value);
        }
    }

    // Link line: project libraries become deps (already listed), vcpkg files
    // become packages, the rest stays as link_libraries / link_options.
    std::set<std::string> stdLibs;
    for (const char* k : {"CMAKE_CXX_STANDARD_LIBRARIES", "CMAKE_C_STANDARD_LIBRARIES"})
        if (auto it = cm_.cache.find(k); it != cm_.cache.end())
            for (auto& x : pkg::splitFragment(it->second)) stdLibs.insert(lower(x));
    for (const auto& f : t.link) {
        for (const auto& tok : pkg::splitFragment(f.fragment)) {
            if (tok.empty()) continue;
            const std::string low = lower(tok);
            if (low == "/subsystem:windows" || low == "-mwindows" || low == "-wl,-subsystem,windows") {
                d.windowsSubsystem = true;
                continue;
            }
            if (f.role != "libraries") {
                if (!f.origin.command.empty() && !isInherited(f.origin)) addUnique(d.linkOptions, tok);
                continue;
            }
            if (tok.starts_with("-Wl,-rpath") || tok.starts_with("-Wl,--enable-new-dtags")) continue;
            if (stdLibs.contains(low)) continue;
            fs::path p = platform::fromUtf8(tok);
            // Ninja links run in the build folder: "libcore.a" can be a project library at its top.
            const std::string atTop = (cm_.buildDir / p).lexically_normal().generic_string();
            const bool looksLikePath = tok.find('/') != std::string::npos || tok.find('\\') != std::string::npos ||
                                       (!tok.starts_with("-") && (artifacts.contains(atTop) || artifacts.contains(withoutSoVersion(atTop))));
            if (looksLikePath && p.is_relative()) p = cm_.buildDir / p;
            if (looksLikePath) {
                const std::string key = p.lexically_normal().generic_string();
                auto ours = artifacts.find(key);
                if (ours == artifacts.end()) ours = artifacts.find(withoutSoVersion(key));
                if (ours != artifacts.end()) {
                    d.linked.insert(windhoverTargetName(ours->second));
                    continue;
                }
                if (const std::string port = owners_.portOf(p); !port.empty()) {
                    if (port == "?") addUnique(d.unknownLinks, key);
                    else addUnique(d.ports, port);
                    continue;
                }
                bool inBuild = false, outside = false;
                const std::string rel = relSource(key, &inBuild, &outside);
                if (outside || inBuild) addUnique(d.unknownLinks, rel);
                addUnique(d.linkLibraries, rel);
                continue;
            }
            if (tok == "-pthread") addUnique(d.linkLibraries, "pthread");
            else if (tok.starts_with("-l") && tok.size() > 2) addUnique(d.linkLibraries, tok.substr(2));
            else if (tok.starts_with("-") || tok.starts_with("/")) addUnique(d.linkOptions, tok);
            else addUnique(d.linkLibraries, tok);
        }
    }

    d.outputName = outputNameOf(t);
    return d;
}

std::map<std::string, Lists> Importer::resolveConfig(const fa::Configuration& c) {
    // Artifacts of project targets, to recognize them on link lines.
    std::map<std::string, std::string> artifacts, idToName;
    std::map<std::string, const fa::Target*> byName;
    for (const auto& t : c.targets) {
        if (t.type == "UTILITY" || t.type == "GLOBAL_TARGET" || isStdModuleTarget(t.name)) continue;
        idToName[t.id] = windhoverTargetName(t.name);
        for (const auto& a : t.artifacts) {
            fs::path p = platform::fromUtf8(a);
            if (p.is_relative()) p = cm_.buildDir / p;
            artifacts[p.lexically_normal().generic_string()] = t.name;
        }
    }
    std::map<std::string, TargetData> data;
    for (const auto& t : c.targets)
        if (idToName.contains(t.id)) data[windhoverTargetName(t.name)] = analyze(t, c.name, artifacts, idToName);

    // Closure and the minimal (direct) dependency set.
    std::map<std::string, std::set<std::string>> closure;
    std::function<const std::set<std::string>&(const std::string&)> close = [&](const std::string& n)
        -> const std::set<std::string>& {
        if (auto it = closure.find(n); it != closure.end()) return it->second;
        auto& out = closure[n];
        for (const auto& d : data[n].deps) {
            if (d == n || !data.contains(d) || data[d].type == "EXECUTABLE") continue;
            out.insert(d);
            const auto sub = close(d);
            out.insert(sub.begin(), sub.end());
        }
        return closure[n];
    };
    for (const auto& [n, _] : data) (void)close(n);
    std::map<std::string, std::vector<std::string>> direct;
    for (const auto& [n, d] : data)
        for (const auto& dep : d.deps) {
            if (!data.contains(dep) || data[dep].type == "EXECUTABLE") continue;
            if (std::ranges::contains(d.objectDeps, dep)) {
                direct[n].push_back(dep);  // another library may bring its usage, but not its objects
                continue;
            }
            bool viaOther = false;
            for (const auto& other : d.deps)
                if (other != dep && data.contains(other) && closure[other].contains(dep)) viaOther = true;
            if (!viaOther) direct[n].push_back(dep);
        }

    // Public items: a library's own items that a dependent inherited.
    auto inheritedHas = [](const TargetData& t, const std::string& kind, const std::string& v) {
        auto it = t.inherited.find(kind);
        return it != t.inherited.end() && std::ranges::contains(it->second, v);
    };
    std::map<std::string, Lists> pub;
    for (const auto& [n, d] : data) {
        const bool iface = d.type == "INTERFACE_LIBRARY";
        for (const auto& [kind, values] : d.own)
            for (const auto& v : values) {
                bool isPublic = iface;
                for (const auto& [m, md] : data)
                    if (closure[m].contains(n) && inheritedHas(md, kind, v)) isPublic = true;
                if (isPublic) pub[n][kind].push_back(v);
            }
    }

    // Public edges: every edge on the path from a target to the library whose
    // public items it inherited, after the first, must pass them on.
    std::set<std::pair<std::string, std::string>> publicEdge;
    for (const auto& [t, td] : data)
        for (const auto& e : closure[t]) {
            bool uses = false;
            for (const auto& [kind, values] : pub[e])
                for (const auto& v : values) uses = uses || inheritedHas(td, kind, v);
            if (!uses) continue;
            std::map<std::string, std::string> parent;
            std::deque<std::string> queue{t};
            parent[t] = "";
            while (!queue.empty() && !parent.contains(e)) {
                const std::string cur = queue.front();
                queue.pop_front();
                for (const auto& nx : direct[cur])
                    if (!parent.contains(nx)) {
                        parent[nx] = cur;
                        queue.push_back(nx);
                    }
            }
            if (!parent.contains(e)) continue;
            for (std::string cur = e; !parent[cur].empty() && parent[cur] != t; cur = parent[cur])
                publicEdge.emplace(parent[cur], cur);
        }

    // A shared library keeps its private dependencies to itself: a target that links one of
    // them too, and gets it no other way, names it.
    for (const auto& [n, d] : data) {
        std::set<std::string> brought;
        std::deque<std::string> queue(direct[n].begin(), direct[n].end());
        while (!queue.empty()) {
            const std::string cur = queue.front();
            queue.pop_front();
            if (!brought.insert(cur).second) continue;
            const bool shared = data[cur].type == "SHARED_LIBRARY" || data[cur].type == "MODULE_LIBRARY";
            for (const auto& nx : direct[cur])
                if (!shared || publicEdge.contains({cur, nx})) queue.push_back(nx);
        }
        for (const auto& dep : d.deps)
            if (d.linked.contains(dep) && data.contains(dep) && !brought.contains(dep)) direct[n].push_back(dep);
    }

    // Packages a library passes on: a dependent sees vcpkg includes without
    // linking the port itself.
    std::map<std::string, Lists> out;
    for (auto& [n, d] : data) {
        Lists& l = out[n];
        const bool lib = d.type != "EXECUTABLE";
        const bool iface = d.type == "INTERFACE_LIBRARY";
        l["sources"] = collapseToGlobs(root_, d.sources, &listings_);
        for (const auto& [kind, values] : d.own)
            for (const auto& v : values) {
                const bool isPublic = pub.contains(n) && pub[n].contains(kind) && std::ranges::contains(pub[n][kind], v);
                l[(isPublic && lib ? (iface ? "interface." : "public.") : "") + kind].push_back(v);
            }
        // Inherited items no project library explains came from INTERFACE or
        // IMPORTED targets that the File API does not describe.
        // With packages, inherited defines and options most likely come from
        // them (the package usage brings them back); without, keep them.
        std::vector<std::string> leftovers, dropped;
        for (const auto& [kind, values] : d.inherited)
            for (const auto& v : values) {
                bool explained = false;
                for (const auto& e : closure[n])
                    if (pub.contains(e) && pub[e].contains(kind) && std::ranges::contains(pub[e][kind], v))
                        explained = true;
                if (explained) continue;
                const std::string what =
                    std::format("{} {}", kind == "includes" ? "include" : kind == "defines" ? "define" : "option", v);
                if (!d.ports.empty() && kind != "includes") {
                    dropped.push_back(what);
                    continue;
                }
                addUnique(l[kind], v);
                leftovers.push_back(what);
            }
        auto joined = [](const std::vector<std::string>& v) {
            std::string list;
            for (const auto& x : v) list += (list.empty() ? "" : ", ") + x;
            return list;
        };
        if (&c == &cm_.configurations.front()) {
            if (!leftovers.empty())
                note(n, "came from an INTERFACE or IMPORTED target that the File API does not describe "
                        "(kept on this target): " + joined(leftovers));
            if (!dropped.empty())
                todo(n, "left out, assuming the packages bring them (add them back if not): " + joined(dropped));
        }
        for (const auto& dep : direct[n])
            (publicEdge.contains({n, dep}) && lib ? l["public_deps"] : l["deps"]).push_back(dep);
        for (const auto& port : d.ports) {
            bool passOn = false;
            if (lib)
                for (const auto& [m, md] : data)
                    if (closure[m].contains(n) && md.packageIncludes && !std::ranges::contains(md.ports, port))
                        passOn = true;
            (passOn ? l["public_packages"] : l["packages"]).push_back(port);
            ports_.insert(port);
        }
        l["link_libraries"] = d.linkLibraries;
        l["link_options"] = d.linkOptions;
        for (auto it = l.begin(); it != l.end();) it = it->second.empty() ? l.erase(it) : std::next(it);
    }
    if (first_.empty()) first_ = data;
    return out;
}

std::string configName(std::string_view cmake) { return lower(cmake); }

CmakeImport Importer::run() {
    CmakeImport result;
    if (cm_.configurations.empty()) {
        result.toml = "# The CMake build tree has no configurations.\n";
        return result;
    }
    // Per configuration, per target lists.
    std::vector<std::pair<std::string, std::map<std::string, Lists>>> perConfig;
    for (const auto& c : cm_.configurations) perConfig.emplace_back(c.name, resolveConfig(c));

    // UTILITY targets (add_custom_target) other than CMake's own.
    static const std::set<std::string> kBuiltinUtility{"ALL_BUILD", "ZERO_CHECK", "INSTALL", "RUN_TESTS",
                                                      "PACKAGE", "Continuous", "Experimental", "Nightly",
                                                      "NightlyMemoryCheck", "edit_cache", "rebuild_cache"};
    const auto join = [](const auto& v) {
        std::string list;
        for (const auto& x : v) list += (list.empty() ? "" : ", ") + x;
        return list;
    };
    std::vector<std::string> customTargets, configured;
    for (const auto& t : cm_.configurations.front().targets)
        if (t.type == "UTILITY" && !kBuiltinUtility.contains(t.name) && !t.name.starts_with("Continuous") &&
            !t.name.starts_with("Experimental") && !t.name.starts_with("Nightly"))
            customTargets.push_back(t.name);
    if (!customTargets.empty())
        note("", "add_custom_target() commands stay in CMake; a [[target.<name>.generate]] step or a script can replace the ones you "
                 "need: " + join(customTargets));
    // configure_file() inputs: files the configure step read that are not CMake code.
    for (const auto& f : cm_.cmakeFiles) {
        if (f.isCMake || f.isExternal || f.isGenerated) continue;
        const std::string file = platform::toUtf8(platform::fromUtf8(f.path).filename());
        if (file == "CMakeLists.txt" || file.ends_with(".cmake") || file == "CMakePresets.json" ||
            file == "CMakeUserPresets.json" ||
            // Install and packaging templates, which no source file reads.
            file.ends_with(".pc.in") || file.ends_with(".cmake.in") || file.ends_with(".cmakein") || file == "vcpkg.json" || file == "vcpkg-configuration.json")
            continue;
        configured.push_back(f.path);
    }

    if (!configured.empty())
        note("", "CMake's configure step reads these, most likely for configure_file(); a [[target.<name>.configure]] step can "
                 "write their output instead: " + join(configured));

    // find_package(): map to ports.
    std::map<std::string, std::string> assumedPorts;  // port -> package name, for hint-table guesses
    for (const auto& p : foundPackages(cm_)) {
        // Programs, and the system thread library (in link_libraries).
        static const std::set<std::string> kNoLibrary{"threads", "ctest", "doxygen", "git", "pkgconfig", "python", "python3", "pythoninterp"};
        if (kNoLibrary.contains(lower(p.name))) continue;
        if (!p.configFile.empty()) {
            const std::string port = owners_.portOf(platform::fromUtf8(p.configFile));
            if (!port.empty() && port != "?") {
                if (!ports_.contains(port))
                    todo("", std::format("find_package({}) found vcpkg port '{}', but no target links a library "
                                         "of it (header-only?): add it to the 'packages' of the targets that use it",
                                         p.name, port));
                ports_.insert(port);
                continue;
            }
        }
        const auto& hints = portHints();
        if (auto it = hints.find(lower(p.name)); it != hints.end()) {
            if (!ports_.contains(it->second)) {
                assumedPorts[it->second] = p.name;
                note("", std::format("find_package({}) was found outside vcpkg, so the draft links that copy. "
                                     "For vcpkg, uncomment '{}' in [dependencies], add it to the 'packages' of the "
                                     "targets that use it, and drop the system paths in their link_libraries",
                                     p.name, it->second));
            }
            continue;
        }
        note("", std::format("find_package({}) has no known vcpkg port; find it in the vcpkg registry, or "
                             "use the system's with {{ pkg_config = [\"<module>\"] }}",
                             p.name));
    }

    if (std::ranges::any_of(opts_.tests, [](const ImportedTest& x) { return x.workingDir.empty(); }))
        note("", "CTest ran the tests in their build folders, Windhover runs them in this folder; set test.working_dir for "
                 "tests that do not find their files");

    // Project-wide language standards.
    std::string cxx, c;
    for (const auto& [n, d] : first_) {
        if (!d.cxxStd.empty() && (cxx.empty() || standardYear(d.cxxStd) > standardYear(cxx))) cxx = d.cxxStd;
        if (!d.cStd.empty() && (c.empty() || standardYear(d.cStd) > standardYear(c))) c = d.cStd;
    }
    const bool gnuC = std::ranges::any_of(first_, [](const auto& e) { return e.second.gnuC; });
    std::string cxxStd, cStd;
    if (!cxx.empty()) {
        const int y = standardYear(cxx);
        cxxStd = y <= 2011 ? "c++11" : y <= 2014 ? "c++14" : y <= 2017 ? "c++17" : y <= 2020 ? "c++20" : y <= 2023 ? "c++23" : "c++26";
        if (y < 2011) todo("", std::format("the project used C++{}; Windhover starts at C++11", cxx));
    }
    if (!c.empty()) {
        const int y = standardYear(c);
        cStd = y <= 2011 ? "c11" : y <= 2017 ? "c17" : "c23";
        if (gnuC && y <= 2017) {
            // c_std means strict C, which hides strdup, M_PI and the like.
            cStd.clear();
            note("", std::format("c_std is left out, so the compiler's default is used: the project used C{} with GNU "
                                 "extensions, and c_std means standard C without them", c));
        } else if (y < 2011) todo("", std::format("the project used C{}; Windhover starts at C11", c));
    }
    for (const auto& [n, d] : first_) {
        if (!d.cxxStd.empty() && d.cxxStd != cxx && standardYear(cxx) > 2011)
            note(n, std::format("CMake built this target as C++{}; Windhover uses one standard per project", d.cxxStd));
    }

    // Emit.
    std::string o;
    o += "# Written by `wind import` from the CMake build folder\n";
    o += std::format("#   {}\n", cm_.buildDir.generic_string());
    std::string cfgList;
    for (const auto& c2 : cm_.configurations) cfgList += (cfgList.empty() ? "" : ", ") + (c2.name.empty() ? "(none)" : c2.name);
    o += std::format("# (configurations: {}). `wind build` builds it. TODO marks what is missing.\n", cfgList);
    o += "format = 1\n\n[project]\n";
    std::string projectName = lower(windhoverTargetName(cm_.projectName.empty() ? platform::toUtf8(cm_.sourceDir.filename()) : cm_.projectName));
    o += std::format("name = {}\n", tomlString(projectName));
    if (!cxxStd.empty()) o += std::format("cxx_std = {}\n", tomlString(cxxStd));
    if (!cStd.empty()) o += std::format("c_std = {}\n", tomlString(cStd));
    o += "\n";

    // Off for a target: std_pch = false in its table.
    o += "[defaults]\nstd_pch = true  # precompiles the standard headers; set it to false in a target that does not build with it\n"
         "project_pch = true  # and the project's own headers that many sources include\n";
    // The code may not compile with it, and it costs MSVC a quarter more time.
    if (opts_.msvc && !permissiveOff_) o += "conformance = \"clang-cl\"  # /permissive-, which CMake did not pass: cl compiles faster without it, clang-cl with it\n";
    o += "\n";

    std::set<std::string> allPorts = ports_;
    for (const auto& [p, _] : assumedPorts) allPorts.insert(p);
    if (!allPorts.empty()) {
        o += "[dependencies]\n";
        for (const auto& p : allPorts)
            o += std::format("{}{} = \"*\"{}\n", assumedPorts.contains(p) ? "# " : "", p.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") ==
                                                       std::string::npos
                                                   ? p
                                                   : tomlString(p),
                             assumedPorts.contains(p) ? "  # assumed from find_package(" + assumedPorts[p] + ")" : "");
        o += "\n";
    }
    if (std::error_code ec; fs::exists(cm_.sourceDir / "vcpkg.json", ec)) {
        o += "[vcpkg]\nmanifest = \"user\"  # keep the project's vcpkg.json while CMake still builds it\n\n";
        note("", "the project's own vcpkg.json stays in charge ([vcpkg] manifest = \"user\"); once CMake no "
                 "longer builds the project, move its dependencies to [dependencies] and delete it");
    }

    // Extra configurations (built-in: debug, release).
    const bool multiConfig = cm_.configurations.size() > 1;
    // Declared configs come first in `wind build`'s default order, so
    // list CMake's own order (its first configuration stays the default).
    bool extraConfigs = false;
    for (const auto& c2 : cm_.configurations) {
        const std::string n = configName(c2.name);
        if (!n.empty() && n != "debug" && n != "release") extraConfigs = true;
    }
    // Optimized builds without debug information, as CMake's Release is: Windhover's own
    // default adds line numbers, which cost compile time.
    using Settings = std::pair<std::string, std::string>;  // optimize, debug_info
    const Settings kDefault{"speed", "lines"};  // of Windhover's release
    const auto settingsOf = [&](const std::string& cmakeName) {
        Settings v = kDefault;
        if (configName(cmakeName) == "minsizerel") v.first = "size";
        else if (max_.contains(cmakeName)) v.first = "max";
        if (debugInfo_.contains(cmakeName)) v.second = "embedded";
        else if (optimized_.contains(cmakeName)) v.second = "none";
        return v;
    };
    Settings release = kDefault;
    bool hasRelease = false;
    for (const auto& c2 : cm_.configurations)
        if (configName(c2.name) == "release") {
            hasRelease = true;
            release = settingsOf(c2.name);
        }
    if (!hasRelease) {  // a tree configured as Debug, say, still knows the flags of Release
        if (auto it = cm_.cache.find("CMAKE_CXX_FLAGS_RELEASE"); it != cm_.cache.end())
            for (const auto& tok : pkg::splitFragment(it->second)) noteFlag("Release", tok);
        release = settingsOf("Release");
    }
    const auto keysOf = [&](const Settings& v, const Settings& base) {
        std::string keys;
        if (v.first != base.first) keys += std::format("optimize = \"{}\"\n", v.first);
        if (v.second != base.second) keys += std::format("debug_info = \"{}\"{}\n", v.second, v.second == "none" ? "  # as CMake built it; \"lines\" for profilers and stack traces" : "");
        return keys;
    };
    // Debug stays the default. link_mode: in projects with many programs, such as one per test, an edit
    // in a library then links that library and not every program.
    const bool manyPrograms = std::ranges::count_if(first_, [](const auto& t) { return t.second.type == "EXECUTABLE"; }) >= 8;
    const std::string debug = std::format("[configs.debug]\n{}\n", manyPrograms ? "link_mode = \"auto\"  # static libraries become shared ones where many programs use them; \"static\" keeps them\n" : "");
    const bool hasDebug = std::ranges::any_of(cm_.configurations, [](const auto& c2) { return configName(c2.name) == "debug"; });
    if (!extraConfigs && (manyPrograms || !keysOf(release, kDefault).empty())) o += debug;
    for (const auto& c2 : cm_.configurations) {
        const std::string n = configName(c2.name);
        const std::string keys = keysOf(settingsOf(c2.name), n == "release" ? kDefault : release);
        if (n.empty()) continue;
        if (n == "debug" || n == "release") {
            if (n == "debug" && extraConfigs) o += debug;
            if (n == "release" && (extraConfigs || !keys.empty())) o += std::format("[configs.release]\n{}\n", keys);
            continue;
        }
        o += std::format("[configs.{}]\ninherits = \"release\"\n", n);
        o += keys + "\n";
    }
    if (const std::string keys = keysOf(release, kDefault); !hasRelease && !keys.empty()) {
        o += "[configs.release]\n" + keys + "\n";
    }
    if (extraConfigs && !hasDebug && manyPrograms) o += debug;
    if (!multiConfig) {
        const std::string n = cm_.configurations.front().name;
        todo("", std::format("only the {} configuration was configured, so per-configuration settings "
                             "($<CONFIG:...>) came out unconditional. Configure with -G \"Ninja Multi-Config\" "
                             "(or Visual Studio) and import again to separate them",
                             n.empty() ? "default" : n));
    }
    note("", "platform conditions (if(WIN32), $<PLATFORM_ID:...>) are resolved for the platform CMake configured "
             "on; add [[target.<name>.when]] blocks for the others");

    if (!opts_.foreignTests.empty()) {
        std::string list;
        for (const auto& t : opts_.foreignTests) list += (list.empty() ? "" : ", ") + t;
        todo("", std::format("{} test{} run{} a program that is not a target of the project (a script?); "
                             "Windhover runs test targets only: {}",
                             opts_.foreignTests.size(), opts_.foreignTests.size() == 1 ? "" : "s",
                             opts_.foreignTests.size() == 1 ? "s" : "", list));
    }
    // One note for all targets that use what CMake generated.
    std::vector<std::string> usesGenerated;
    for (const auto& [n, d] : first_)
        if (!d.buildIncludes.empty() || std::ranges::any_of(d.generated, [&](const auto& g) { return std::ranges::contains(d.sources, g); }) ||
            (!d.pchHeader.empty() && d.pchHeader.ends_with("cmake_pch.hxx")))
            usesGenerated.push_back(n);
    if (!usesGenerated.empty()) {
        const std::string dir = relSource(platform::toUtf8(cm_.buildDir));
        note("", std::format("sources and headers that CMake generated are used from {}, so keep that folder{}. "
                             "[[target.<name>.generate]] and configure steps can replace them. Used by: {}",
                             dir, opts_.again.empty() ? "" : " (`" + opts_.again + "` makes it again, on another computer say)", join(usesGenerated)));
    }
    // Project-wide remarks go first.
    for (const auto& t : todos_[""]) {
        o += "# TODO: " + t + "\n";
        result.todos.push_back(t);
    }
    for (const auto& t : notes_[""]) o += "# Note: " + t + "\n";
    if (!todos_[""].empty() || !notes_[""].empty()) o += "\n";

    static const std::vector<std::string> kOrder{
        "sources",         "deps",          "public_deps",          "packages",
        "public_packages", "includes",      "defines",              "compile_options",
        "link_options",    "link_libraries", "public.includes",     "public.defines",
        "public.compile_options", "interface.includes", "interface.defines", "interface.compile_options"};
    std::map<std::string, std::vector<const ImportedTest*>> tests;  // CMake target -> its tests
    std::map<std::string, std::vector<const ImportedTest*>> byOutput;
    for (const auto& t : opts_.tests) {
        const bool exitCode = std::ranges::none_of(t.otherProperties, [](const std::string& p) {
            return p == "PASS_REGULAR_EXPRESSION" || p == "WILL_FAIL";
        });
        (exitCode ? tests : byOutput)[t.target].push_back(&t);
    }
    // Debug files can have a postfix ("fmtd"), so names come from Release where there is one.
    std::map<std::string, std::string> releaseNames;
    for (const auto& c2 : cm_.configurations)
        if (configName(c2.name) == "release")
            for (const auto& t : c2.targets) releaseNames[windhoverTargetName(t.name)] = outputNameOf(t);
    std::set<std::pair<std::string, std::string>> outputs;  // type, file name
    const std::string srcAbs = root_.lexically_normal().generic_string();
    const std::string buildAbs = cm_.buildDir.lexically_normal().generic_string();
    for (const auto& t : cm_.configurations.front().targets) {
        if (isStdModuleTarget(t.name)) continue;
        const std::string n = windhoverTargetName(t.name);
        if (!first_.contains(n)) continue;
        const TargetData& d = first_[n];
        std::vector<std::string> testLines;
        std::vector<std::string> testTodos;
        if (auto it = tests.find(t.name); it != tests.end()) {
            const ImportedTest& test = *it->second.front();
            std::vector<std::string> args;
            bool machinePaths = false;
            for (const auto& a : test.args) {
                fs::path p = platform::fromUtf8(a);
                std::string r = a;
                if (p.is_absolute()) {
                    bool inBuild = false, outside = false;
                    r = relSource(a, &inBuild, &outside);
                    machinePaths = machinePaths || inBuild || outside;
                }
                args.push_back(r);
            }
            if (!args.empty()) testLines.push_back("test.args = " + tomlList(args));
            if (test.discovered) {
                testLines.push_back("test.parallel_cases = true  # CTest ran each case on its own");
                notes_[n].push_back("the tests came from gtest_discover_tests() or catch_discover_tests(): set test.args, "
                                    "test.working_dir, test.labels and test.timeout if that call sets them");
            }
            if (!test.labels.empty()) testLines.push_back("test.labels = " + tomlList(test.labels));
            if (test.timeout > 0) testLines.push_back(std::format("test.timeout = {}", test.timeout));
            if (!test.workingDir.empty()) {
                bool inBuild = false, outside = false;
                const std::string dir = relSource(test.workingDir, &inBuild, &outside);
                machinePaths = machinePaths || inBuild || outside;
                if (dir != ".") testLines.push_back("test.working_dir = " + tomlString(dir));
            }
            if (machinePaths) testTodos.push_back("test.args or test.working_dir names paths of this machine or of the CMake build tree");
            if (!test.otherProperties.empty()) {
                std::string list;
                for (const auto& p : test.otherProperties) list += (list.empty() ? "" : ", ") + p;
                testTodos.push_back(std::format("test '{}' sets {}, which Windhover does not support", test.name, list));
            }
            if (it->second.size() > 1) {
                std::string list;
                for (std::size_t i = 1; i < it->second.size(); ++i) list += (i > 1 ? ", " : "") + it->second[i]->name;
                testTodos.push_back(std::format("CMake ran this program in more tests ({}); Windhover has one test per "
                                                "target (test '{}' was kept)",
                                                list, test.name));
            }
        }
        std::string type;
        if (d.type == "EXECUTABLE") type = tests.contains(t.name) ? "test" : "executable";
        else if (d.type == "STATIC_LIBRARY" || d.type == "INTERFACE_LIBRARY") type = "static";
        else if (d.type == "OBJECT_LIBRARY") type = "object";
        else if (d.type == "SHARED_LIBRARY" || d.type == "MODULE_LIBRARY") type = "shared";
        else continue;
        ++result.targets;
        auto& tt = todos_[n];
        auto& notes = notes_[n];
        if (n != t.name) notes.insert(notes.begin(), std::format("renamed from CMake target '{}'", t.name));
        if (d.type == "MODULE_LIBRARY") notes.push_back("was a MODULE library (a plugin); Windhover builds it as shared");
        if (d.type == "INTERFACE_LIBRARY") notes.push_back("was an INTERFACE library; Windhover builds it as a static library without sources");
        std::vector<std::string> missing;
        for (const auto& g : d.generated)
            if (!std::ranges::contains(d.sources, g)) missing.push_back(g);
        if (!missing.empty())
            tt.push_back("left out generated sources that do not exist yet; build the project with CMake and import that build folder, or add a "
                         "[[target." + n + ".generate]] step for: " + join(missing));
        if (!d.emptyBuildIncludes.empty())
            notes.push_back("left out include folders of the CMake build folder that hold no headers: " + join(d.emptyBuildIncludes));
        if (!d.outside.empty()) {
            std::string list;
            for (const auto& g : d.outside) list += (list.empty() ? "" : ", ") + g;
            fs::path common = root_.lexically_normal();
            for (const auto& g : d.outside)
                while (common.has_relative_path() &&
                       platform::fromUtf8(g).lexically_relative(common).generic_string().starts_with(".."))
                    common = common.parent_path();
            tt.push_back("left out sources outside the manifest's folder; " +
                         (common.has_relative_path() ? "import with -o " + (common / "windhover.toml").generic_string() + " to include them: "
                                                     : std::string("copy them into the project: ")) + list);
        }
        if (!d.unknownLinks.empty()) {
            std::string list;
            for (const auto& g : d.unknownLinks) list += (list.empty() ? "" : ", ") + g;
            notes.push_back("links libraries by path; replace them with packages where you can: " + list);
        }
        if (d.groupsDiffer) tt.push_back("some sources had their own flags (set_source_files_properties); "
                                         "Windhover applies one set per target");
        if (d.importStdCompat) tt.push_back("imports std.compat, which Windhover does not build; use `import std;` with import_std = true");
        if (d.pch && d.pchHeader.empty()) tt.push_back("used target_precompile_headers; set pch = \"<header>\"");
        for (const auto& dep : d.deps)
            if (!first_.contains(dep)) tt.push_back("depended on '" + dep + "', which was not migrated");
            else if (first_[dep].type == "EXECUTABLE")
                notes.push_back("was built after program '" + dep + "' (add_dependencies); Windhover orders only "
                             "libraries it links and generator tools");
        if (auto it = byOutput.find(t.name); it != byOutput.end()) {
            std::string list;
            for (const auto* x : it->second) list += (list.empty() ? "" : ", ") + x->name;
            tt.push_back("CMake judged these tests by their output or expected them to fail, which Windhover does not "
                         "support, so they were left out: " + list);
        }
        tt.insert(tt.end(), testTodos.begin(), testTodos.end());
        // Values that hard-code this machine's folders.
        {
            std::vector<std::string> pinned;
            for (const auto& [cn, lists] : perConfig)
                if (auto it = lists.find(n); it != lists.end())
                    for (const auto& [key, values] : it->second)
                        for (const auto& v : values)
                            if ((!srcAbs.empty() && v.find(srcAbs) != std::string::npos) ||
                                (!buildAbs.empty() && v.find(buildAbs) != std::string::npos))
                                addUnique(pinned, std::format("{} {}", key.ends_with("defines") ? "define" : key.ends_with("includes") ? "include" : key, v));
            if (!pinned.empty()) {
                std::string list;
                for (const auto& x : pinned) list += (list.empty() ? "" : ", ") + x;
                tt.push_back("these values name folders of this machine: " + list);
            }
        }

        std::string outputName = releaseNames.contains(n) ? releaseNames[n] : d.outputName;
        if (!outputs.insert({type == "test" ? "executable" : type, outputName.empty() ? n : outputName}).second) {
            notes.push_back(std::format("another target is named {} too, so this one keeps its own name", outputName));
            outputName.clear();
        }
        o += std::format("[target.{}]\n", n);
        for (const auto& x : tt) {
            o += "# TODO: " + x + "\n";
            result.todos.push_back(std::format("{}: {}", n, x));
        }
        for (const auto& x : notes) o += "# Note: " + x + "\n";
        o += std::format("type = {}\n", tomlString(type));
        if (!outputName.empty()) o += std::format("output_name = {}\n", tomlString(outputName));
        if (!d.pchHeader.empty()) o += std::format("pch = {}\n", tomlString(d.pchHeader));
        if (d.windowsSubsystem) o += "subsystem = \"windows\"\n";
        if (d.importStd) o += "import_std = true\n";

        // Common lists, then per-configuration extras.
        Lists common;
        std::vector<std::pair<std::string, Lists>> extras;
        for (const auto& key : kOrder) {
            std::vector<std::string> inAll;
            const Lists* firstLists = perConfig.front().second.contains(n) ? &perConfig.front().second.at(n) : nullptr;
            if (firstLists && firstLists->contains(key))
                for (const auto& v : firstLists->at(key)) {
                    bool everywhere = true;
                    for (const auto& [cn, lists] : perConfig) {
                        auto it = lists.find(n);
                        if (it == lists.end() || !it->second.contains(key) ||
                            !std::ranges::contains(it->second.at(key), v))
                            everywhere = false;
                    }
                    if (everywhere) inAll.push_back(v);
                }
            if (!inAll.empty()) common[key] = inAll;
        }
        if (multiConfig)
            for (const auto& [cn, lists] : perConfig) {
                Lists extra;
                if (auto it = lists.find(n); it != lists.end())
                    for (const auto& [key, values] : it->second)
                        for (const auto& v : values)
                            if (!common.contains(key) || !std::ranges::contains(common[key], v)) extra[key].push_back(v);
                if (!extra.empty()) extras.emplace_back(configName(cn), std::move(extra));
            }
        if (!common.contains("sources") && type != "static" && type != "shared")
            o += d.generated.empty() ? "sources = []  # TODO: CMake reported no sources\n"
                                     : "sources = []  # TODO: CMake has not generated them yet: build with CMake once, then import again\n";
        for (const auto& key : kOrder)
            if (common.contains(key)) o += std::format("{} = {}\n", key, tomlList(common[key]));
        for (const auto& l : testLines) o += l + "\n";
        o += "\n";
        for (const auto& [cn, extra] : extras) {
            o += std::format("[[target.{}.when]]\ncfg = 'config = \"{}\"'\n", n, cn);
            for (const auto& key : kOrder)
                if (extra.contains(key)) o += std::format("{} = {}\n", key, tomlList(extra.at(key)));
            o += "\n";
        }
    }
    while (o.ends_with("\n\n")) o.pop_back();
    result.toml = std::move(o);
    return result;
}

}  // namespace

std::string windhoverTargetName(std::string_view cmakeName) {
    std::string out;
    for (char c : cmakeName) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
        out += ok ? c : '_';
    }
    if (out.empty() || !std::isalpha(static_cast<unsigned char>(out.front()))) out.insert(0, "t_");
    return out;
}

std::vector<std::string> collapseToGlobs(const fs::path& root, std::vector<std::string> files, fp::DirListings* listings) {
    std::ranges::sort(files);
    files.erase(std::unique(files.begin(), files.end()), files.end());
    std::set<std::string> remaining(files.begin(), files.end());
    std::vector<std::string> out;
    fp::GlobOptions opts;
#ifdef _WIN32
    opts.caseInsensitive = true;
#endif
    // Candidate patterns, shallowest folder first: "dir/**/*.ext", then "dir/*.ext".
    auto tryPattern = [&](const std::string& pattern, bool acrossFolders) {
        // A glob must stand for two files or more, all of this target: look
        // at the folders only if enough of its files match.
        if (std::ranges::count_if(remaining, [&](const std::string& f) {
                return fp::globMatch(pattern, f, opts.caseInsensitive);
            }) < 2)
            return;
        const auto r = fp::expandGlob(root, pattern, opts, listings);
        if (r.files.size() < 2) return;
        std::set<std::string> dirs;
        for (const auto& f : r.files) {
            if (!remaining.contains(f)) return;
            dirs.insert(f.substr(0, f.rfind('/') == std::string::npos ? 0 : f.rfind('/')));
        }
        if (acrossFolders && dirs.size() < 2) return;  // "**" only pays off when it spans more than one folder
        for (const auto& f : r.files) remaining.erase(f);
        out.push_back(pattern);
    };
    std::vector<std::pair<std::size_t, std::string>> recursive, flat;
    std::set<std::string> seen;
    for (const auto& f : files) {
        const auto slash = f.rfind('/');
        const auto dot = f.rfind('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) continue;
        if (fp::hasGlobChars(f)) continue;
        const std::string ext = f.substr(dot);
        const std::string dir = slash == std::string::npos ? "" : f.substr(0, slash);
        const std::string flatPattern = (dir.empty() ? "" : dir + "/") + "*" + ext;
        if (seen.insert(flatPattern).second) flat.emplace_back(std::ranges::count(dir, '/'), flatPattern);
        // Every ancestor folder, for "**".
        std::string anc = dir;
        while (true) {
            const std::string p = (anc.empty() ? "" : anc + "/") + "**/*" + ext;
            if (seen.insert(p).second) recursive.emplace_back(anc.empty() ? 0 : std::ranges::count(anc, '/') + 1, p);
            if (anc.empty()) break;
            const auto s = anc.rfind('/');
            anc = s == std::string::npos ? "" : anc.substr(0, s);
        }
    }
    std::ranges::sort(recursive);
    std::ranges::sort(flat);
    for (const auto& [depth, p] : recursive) tryPattern(p, true);
    for (const auto& [depth, p] : flat) tryPattern(p, false);
    out.insert(out.end(), remaining.begin(), remaining.end());
    // Globs first (in the order found), then the files no glob covers.
    return out;
}

CmakeImport importCmake(const fa::Codemodel& cm, const CmakeImportOptions& opts) {
    Importer imp(cm, opts);
    return imp.run();
}

}  // namespace windhover::exporter
