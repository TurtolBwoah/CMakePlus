#include <windhover/model/model.hpp>
#include <windhover/model/project_pch.hpp>

#include <windhover/diag/log.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/fp/glob.hpp>
#include <windhover/model/std_headers.hpp>
#include <windhover/pkg/compat.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <ranges>
#include <set>
#include <unordered_map>

namespace windhover::model {

namespace tc = toolchain;
namespace mf = manifest;

std::string_view toString(TargetKind k) noexcept {
    switch (k) {
        case TargetKind::Executable: return "executable";
        case TargetKind::StaticLibrary: return "static";
        case TargetKind::SharedLibrary: return "shared";
        case TargetKind::ObjectLibrary: return "object";
    }
    return "?";
}

namespace {

#ifdef _WIN32
constexpr bool kCaseInsensitive = true;
#else
constexpr bool kCaseInsensitive = false;
#endif

tc::Optimize conv(mf::Optimize v) {
    switch (v) {
        case mf::Optimize::None: return tc::Optimize::None;
        case mf::Optimize::Size: return tc::Optimize::Size;
        case mf::Optimize::Speed: return tc::Optimize::Speed;
        case mf::Optimize::Max: return tc::Optimize::Max;
    }
    return tc::Optimize::None;
}
tc::DebugInfo conv(mf::DebugInfo v) {
    return v == mf::DebugInfo::None ? tc::DebugInfo::None
         : v == mf::DebugInfo::Lines ? tc::DebugInfo::Lines
         : v == mf::DebugInfo::Split ? tc::DebugInfo::Split
                                     : tc::DebugInfo::Embedded;
}
tc::Runtime conv(mf::Runtime v) {
    switch (v) {
        case mf::Runtime::Dynamic: return tc::Runtime::Dynamic;
        case mf::Runtime::DynamicDebug: return tc::Runtime::DynamicDebug;
        case mf::Runtime::Static: return tc::Runtime::Static;
        case mf::Runtime::StaticDebug: return tc::Runtime::StaticDebug;
    }
    return tc::Runtime::DynamicDebug;
}
tc::Warnings conv(mf::Warnings v) {
    switch (v) {
        case mf::Warnings::Off: return tc::Warnings::Off;
        case mf::Warnings::Default: return tc::Warnings::Default;
        case mf::Warnings::High: return tc::Warnings::High;
        case mf::Warnings::Max: return tc::Warnings::Max;
    }
    return tc::Warnings::Default;
}
tc::CxxStd conv(mf::CxxStd v) {
    switch (v) {
        case mf::CxxStd::Cxx11: return tc::CxxStd::Cxx11;
        case mf::CxxStd::Cxx14: return tc::CxxStd::Cxx14;
        case mf::CxxStd::Cxx17: return tc::CxxStd::Cxx17;
        case mf::CxxStd::Cxx20: return tc::CxxStd::Cxx20;
        case mf::CxxStd::Cxx23: return tc::CxxStd::Cxx23;
        case mf::CxxStd::Cxx26: return tc::CxxStd::Cxx26;
    }
    return tc::CxxStd::Cxx20;
}
tc::CStd conv(mf::CStd v) {
    switch (v) {
        case mf::CStd::C11: return tc::CStd::C11;
        case mf::CStd::C17: return tc::CStd::C17;
        case mf::CStd::C23: return tc::CStd::C23;
    }
    return tc::CStd::C17;
}

tc::Lto conv(mf::Lto v) {
    switch (v) {
        case mf::Lto::Off: return tc::Lto::Off;
        case mf::Lto::Thin: return tc::Lto::Thin;
        case mf::Lto::Full: return tc::Lto::Full;
    }
    return tc::Lto::Off;
}

// Each program optimizes the libraries it links again, and test programs are
// many. They take ordinary code instead, which the compiler writes once, next to
// the LTO code, for sources that other programs need too.
void linkTestsWithoutLto(ProjectModel& pm) {
    const auto linked = [](const Target& t) { return t.kind == TargetKind::Executable || t.kind == TargetKind::SharedLibrary; };
    std::vector<bool> tested(pm.targets.size()), shipped(pm.targets.size());
    for (const auto& t : pm.targets) {
        if (!linked(t)) continue;
        auto& users = t.test ? tested : shipped;
        users[t.id.v] = true;
        for (const auto dep : t.linkDeps)
            if (!linked(pm.targets[dep.v])) users[dep.v] = true;
    }
    // The objects of an object library go into what depends on it, which comes later in the list.
    for (const auto& t : pm.targets | std::views::reverse)
        for (const auto dep : t.directDeps) {
            if (pm.targets[dep.v].kind != TargetKind::ObjectLibrary) continue;
            if (tested[t.id.v]) tested[dep.v] = true;
            if (shipped[t.id.v]) shipped[dep.v] = true;
        }
    // A source that a test lists itself still compiles once.
    std::map<std::string, std::vector<std::uint32_t>> usersOf;
    for (const auto& t : pm.targets)
        for (const auto& s : t.sources) usersOf[s.path].push_back(t.id.v);
    for (const auto& [path, users] : usersOf) {
        if (!std::ranges::any_of(users, [&](auto u) { return tested[u]; }) || !std::ranges::any_of(users, [&](auto u) { return shipped[u]; })) continue;
        for (const auto u : users) tested[u] = shipped[u] = true;
    }
    for (auto& t : pm.targets) {
        if (!tested[t.id.v]) continue;
        if (shipped[t.id.v]) t.compile.fatLto = true;
        else t.compile.lto = tc::Lto::Off;
    }
    for (auto& t : pm.targets) {
        if (!linked(t)) continue;
        if (t.test) t.link.lto = tc::Lto::Off;
        const auto fat = [&](TargetId d) { return pm.targets[d.v].compile.fatLto; };
        t.link.fatLto = t.compile.fatLto || std::ranges::any_of(t.linkDeps, fat) || std::ranges::any_of(t.directDeps, fat);
    }
}

ResolvedConfig builtin(std::string_view name) {
    ResolvedConfig c;
    c.name = std::string(name);
    if (name == "release") {
        c.optimize = mf::Optimize::Speed;
        c.debugInfo = mf::DebugInfo::Lines;
        c.runtime = mf::Runtime::Dynamic;
        c.determinism = mf::Determinism::Strict;
    } else {
        c.debugInfo = mf::DebugInfo::Split;  // Doc 19 P2: faster links; /Z7 on MSVC as before
    }
    // "debug" and any new config without `inherits` start from the debug defaults.
    return c;
}

std::optional<std::pair<toolchain::Language, bool>> classify(std::string_view path) {
    // Returns (language, compiled). Headers are allowed in `sources` (for IDEs)
    // but are not compiled.
    const auto dot = path.find_last_of('.');
    if (dot == std::string_view::npos) return std::nullopt;
    const std::string ext = fp::asciiLower(path.substr(dot));
    if (ext == ".c") return std::pair{tc::Language::C, true};
    if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c++" || isModuleFile(path))
        return std::pair{tc::Language::Cxx, true};
    if (ext == ".m") return std::pair{tc::Language::ObjC, true};
    if (ext == ".mm") return std::pair{tc::Language::ObjCxx, true};
    if (ext == ".s") return std::pair{tc::Language::Asm, true};  // and .S
    if (ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".hxx" || ext == ".inl" || ext == ".ipp")
        return std::pair{tc::Language::Cxx, false};
    return std::nullopt;
}

// Appends with dedup. keepFirst: includes (search order); otherwise keep last
// (defines and options: the later, higher-precedence value wins).
template <class T>
void dedup(std::vector<T>& v, bool keepFirst) {
    std::vector<T> out;
    if (keepFirst) {
        for (auto& x : v)
            if (std::ranges::find(out, x) == out.end()) out.push_back(std::move(x));
    } else {
        for (std::size_t i = v.size(); i-- > 0;)
            if (std::ranges::find(out, v[i]) == out.end()) out.push_back(std::move(v[i]));
        std::ranges::reverse(out);
    }
    v = std::move(out);
}

struct Exported {
    std::vector<std::string> genHeaders;
    std::vector<tc::IncludeDir> includes;
    std::vector<std::string> defines, compileOptions, linkOptions, linkLibraries;
};

class Builder {
public:
    Builder(const mf::Manifest& m, const tc::Toolchain& tc, diag::Diagnostics& d, const pkg::PackageSet* pkgs)
        : m_(m), tc_(tc), diags_(d), pkgs_(pkgs) {}

    // Building for another platform: the programs of host_tool targets, by
    // name, which the build of the same config for this machine makes.
    std::map<std::string, std::string> hostTools_;
    bool keepStatic_ = false;  // see buildModel()

    Result<ProjectModel> run(std::string_view configName);

private:
    // The directory a target's relative paths are resolved against: its
    // workspace member directory, or the root.
    const std::filesystem::path& dirOf(const mf::Target& t) const { return t.origin ? t.origin->dir : m_.dir; }
    std::string absDir(const mf::Target& t, const std::string& rel) const {
        return fp::joinPath(platform::toUtf8(dirOf(t)), rel);
    }
    const mf::Defaults& defaultsOf(const mf::Target& t) const { return t.origin ? t.origin->defaults : m_.defaults; }
    void addUsage(const mf::Target& t, const mf::Usage& u, Exported& e) const {
        for (const auto& i : u.includes) e.includes.push_back({absDir(t, i.value), false});
        for (const auto& d : u.defines) e.defines.push_back(d.value);
        for (const auto& o : u.compileOptions) e.compileOptions.push_back(o.value);
        for (const auto& o : u.linkOptions) e.linkOptions.push_back(o.value);
        for (const auto& l : u.linkLibraries) e.linkLibraries.push_back(l.value);
    }
    // What a source or header of the project includes, read once.
    struct FileIncludes {
        std::vector<std::string> standard;
        std::vector<IncludeLine> other;
        std::vector<std::uint64_t> macros;  // it defines
        std::vector<std::string> quietMacros;
        bool definesLibraryMacro = false;
    };
    struct StdHeaderScan {
        std::set<std::string> headers;
        std::set<std::string> quietMacros;
        // Files that define a macro the standard headers read, or include one that does.
        std::set<std::string> needMacroFirst;
    };
    const FileIncludes& includesOf(const std::string& path);
    StdHeaderScan scanStdHeaders(const Target& t);
    bool wantsDefaultStdPch(const mf::Target& mt, const Target& t) const;

    // Package usage (Doc 9 §9.6): includes are external, link items go with
    // the target's link libraries. Unresolved references were reported by
    // checkPackages.
    void addPackages(const mf::StringList& refs, Exported& e) const {
        if (!pkgs_) return;
        for (const auto& r : refs) {
            const pkg::PackageUsage* u = pkgs_->usage(r.value, debugRuntime_);
            if (!u) continue;
            for (const auto& i : u->includes) e.includes.push_back({i, true});
            e.defines.insert(e.defines.end(), u->defines.begin(), u->defines.end());
            e.compileOptions.insert(e.compileOptions.end(), u->compileOptions.begin(), u->compileOptions.end());
        }
    }
    void addPackageLinks(const mf::StringList& refs, std::vector<std::string>& libs) {
        if (!pkgs_) return;
        for (const auto& r : refs)
            if (const pkg::PackageUsage* u = pkgs_->usage(r.value, debugRuntime_)) {
                libs.insert(libs.end(), u->linkItems.begin(), u->linkItems.end());
                const auto addBin = [&](const std::string& bin) {
                    if (!bin.empty() && std::ranges::find(binDirs_, bin) == binDirs_.end()) binDirs_.push_back(bin);
                };
                addBin(pkgs_->binDir(r.value, debugRuntime_));
                if (const auto* found = pkgs_->find(r.value); found->how == "conan" || found->how == "nuget")
                    for (const auto& dll : u->runtimeDlls) addBin(platform::toUtf8(platform::fromUtf8(dll).parent_path()));
            }
    }
    static void append(Exported& into, const Exported& from) {
        into.genHeaders.insert(into.genHeaders.end(), from.genHeaders.begin(), from.genHeaders.end());
        into.includes.insert(into.includes.end(), from.includes.begin(), from.includes.end());
        into.defines.insert(into.defines.end(), from.defines.begin(), from.defines.end());
        into.compileOptions.insert(into.compileOptions.end(), from.compileOptions.begin(), from.compileOptions.end());
        into.linkOptions.insert(into.linkOptions.end(), from.linkOptions.begin(), from.linkOptions.end());
        into.linkLibraries.insert(into.linkLibraries.end(), from.linkLibraries.begin(), from.linkLibraries.end());
    }

    const Exported& exported(std::size_t t);
    // Whether an edit in some static library links many programs again.
    bool manyUseOneLibrary() const {
        constexpr std::size_t kMany = 8;
        std::vector<std::size_t> users(m_.targets.size());
        for (const auto& program : m_.targets) {
            if (program.type.value != mf::TargetType::Executable && program.type.value != mf::TargetType::Test) continue;
            std::vector<bool> seen(m_.targets.size());
            auto visit = [&](auto&& self, const mf::Target& t) -> void {
                for (const auto* d : edgesOf(t)) {
                    const std::size_t i = index_.at(d->value);
                    if (seen[i]) continue;
                    seen[i] = true;
                    ++users[i];
                    self(self, m_.targets[i]);
                }
            };
            visit(visit, program);
        }
        for (std::size_t i = 0; i < users.size(); ++i)
            if (users[i] >= kMany && m_.targets[i].type.value == mf::TargetType::Static && !m_.targets[i].sources.empty()) return true;
        return false;
    }
    // Targets `t` needs built first: deps, public deps and host tools it runs.
    std::vector<const mf::Located<std::string>*> edgesOf(const mf::Target& t) const {
        std::vector<const mf::Located<std::string>*> v;
        for (const auto& d : t.publicDeps) v.push_back(&d);
        for (const auto& d : t.deps) v.push_back(&d);
        for (const auto& g : t.generates)
            if (isToolTarget(g.tool.value)) v.push_back(&g.tool);
        return v;
    }
    bool isToolTarget(const std::string& name) const {
        return index_.contains(name) &&
               std::ranges::none_of(m_.tools, [&](const mf::ToolDecl& d) { return d.name.value == name; });
    }
    std::string genDirOf(const std::string& target) const {
        return fp::joinPath(platform::toUtf8(m_.dir), std::format("out/{}/gen/{}", configName_, target));
    }
    // Generated outputs of `t` that are headers (not compiled), and whether
    // each is visible to dependents (public_headers).
    std::vector<std::pair<std::string, bool>> genHeadersOf(const mf::Target& t) const;
    void planGenerates(const mf::Target& mt, Target& t, bool& ok);
    std::string configName_;
    std::optional<diag::Error> checkCycles();
    std::optional<diag::Error> checkPackages(const ResolvedConfig& cfg) const;
    std::optional<diag::Error> applyReleaseInDebug(ResolvedConfig& cfg) const;
    std::optional<diag::Error> checkLibraryCompat(const ResolvedConfig& cfg) const;
    void expandSources(const mf::Target& t, Target& out, std::set<std::string>& dirs, bool& ok);
    void collectLinkItems(std::size_t t, std::vector<std::size_t>& seq, std::vector<std::string>& libs, int depth);

    const mf::Manifest& m_;
    const tc::Toolchain& tc_;
    diag::Diagnostics& diags_;
    std::map<std::string, std::size_t, std::less<>> index_;
    std::vector<std::optional<Exported>> exported_;
    const pkg::PackageSet* pkgs_ = nullptr;
    bool debugRuntime_ = false;
    std::map<std::string, FileIncludes> fileIncludes_;
    std::map<std::string, bool> isFile_;
    // By include folders, then the including file's folder (of "x.h") and name: the header, or "".
    // Most targets share both.
    std::map<std::string, std::unordered_map<std::string, std::string>> resolved_;
    std::vector<std::string> binDirs_;  // package bin folders linked by the current target
};

std::optional<diag::Error> Builder::checkCycles() {
    // DFS with colors over deps + public_deps; report the first cycle path in
    // user vocabulary (E2001, Doc 5 §5.5). Self-loops are rejected by the manifest.
    const auto& ts = m_.targets;
    std::vector<int> color(ts.size(), 0);
    std::vector<std::size_t> stack;
    std::vector<const mf::Located<std::string>*> edges;
    std::optional<diag::Error> found;
    auto visit = [&](auto&& self, std::size_t i) -> void {
        if (found) return;
        color[i] = 1;
        stack.push_back(i);
        {
            for (const auto* dp : edgesOf(ts[i])) {
                const auto& d = *dp;
                auto it = index_.find(d.value);
                if (it == index_.end()) continue;
                const std::size_t j = it->second;
                edges.push_back(&d);
                if (color[j] == 1) {
                    auto pos = std::ranges::find(stack, j);
                    std::string chain;
                    for (auto k = pos; k != stack.end(); ++k) chain += ts[*k].name.value + " -> ";
                    chain += ts[j].name.value;
                    diag::Error e = diag::makeError("E2001", "dependency cycle between targets");
                    e.loc = d.loc;
                    e.label = std::format("`{}` depends on `{}`", ts[i].name.value, d.value);
                    e.notes.push_back("cycle: " + chain);
                    e.help.push_back("move the shared code into a third target");
                    found = std::move(e);
                    return;
                }
                if (color[j] == 0) self(self, j);
                if (found) return;
                edges.pop_back();
            }
        }
        stack.pop_back();
        color[i] = 2;
    };
    for (std::size_t i = 0; i < ts.size() && !found; ++i)
        if (color[i] == 0) visit(visit, i);
    return found;
}

std::optional<diag::Error> Builder::applyReleaseInDebug(ResolvedConfig& cfg) const {
    // Global release_in_debug (Doc 9 §9.7): dependencies are built Release
    // only, so a debug-runtime config is rewritten to the matching release
    // runtime ("debug (release-runtime)"). Asking for a debug runtime
    // explicitly is a contradiction (E0701).
    const bool rid = m_.vcpkg && m_.vcpkg->releaseInDebug && m_.vcpkg->releaseInDebug->value &&
                     !m_.dependencies.empty();
    if (!rid) return std::nullopt;
    if (cfg.runtime != mf::Runtime::DynamicDebug && cfg.runtime != mf::Runtime::StaticDebug) return std::nullopt;
    std::string cur = cfg.name;
    for (int guard = 0; guard < 64; ++guard) {
        auto it = std::ranges::find_if(m_.configs, [&](const mf::Config& c) { return c.name.value == cur; });
        if (it == m_.configs.end()) break;
        if (it->runtime) {
            auto e = diag::makeError(
                "E0701", std::format("config '{}' sets runtime = \"{}\" but [vcpkg] release_in_debug = true requires "
                                     "a release runtime",
                                     cfg.name, mf::toString(it->runtime->value)));
            e.loc = it->runtime->loc;
            e.help.push_back(std::format("remove the runtime setting (windhover then uses \"{}\"), or remove "
                                         "release_in_debug",
                                         cfg.runtime == mf::Runtime::StaticDebug ? "static" : "dynamic"));
            return e;
        }
        if (!it->inherits) break;
        cur = it->inherits->value;
    }
    cfg.runtime = cfg.runtime == mf::Runtime::StaticDebug ? mf::Runtime::Static : mf::Runtime::Dynamic;
    return std::nullopt;
}

std::optional<diag::Error> Builder::checkLibraryCompat(const ResolvedConfig& cfg) const {
    // Doc 9 §9.8: read what MSVC recorded in each prebuilt static library and
    // stop before linking when it cannot work (LNK2038 / LNK1112 otherwise).
    if (!pkgs_ || (tc_.family() != tc::Family::Msvc && tc_.family() != tc::Family::ClangCl)) return std::nullopt;
    const bool staticCrt = cfg.runtime == mf::Runtime::Static || cfg.runtime == mf::Runtime::StaticDebug;
    const std::string_view wantRt = pkg::runtimeLibraryName(staticCrt, debugRuntime_);
    const std::string wantIdl = debugRuntime_ ? "2" : "0";
    const std::uint16_t wantMachine = pkg::machineFor(tc_.packageBuildInfo().arch);
    const auto cacheFile = m_.dir / ".windhover" / "libinfo.txt";
    std::set<std::string> checked;
    for (const auto& t : m_.targets)
        for (const auto* list : {&t.packages, &t.publicPackages})
            for (const auto& r : *list) {
                const pkg::PackageUsage* u = pkgs_->usage(r.value, debugRuntime_);
                if (!u) continue;
                const auto port = mf::parsePackageRef(r.value).port;
                const bool rid = std::ranges::contains(pkgs_->releaseInDebug, port);
                for (const auto& lib : u->linkItems) {
                    if (lib.size() < 5 || fp::asciiLower(lib.substr(lib.size() - 4)) != ".lib" || !checked.insert(lib).second)
                        continue;
                    auto info = pkg::libInfo(platform::fromUtf8(lib), cacheFile);
                    if (!info) {
                        diags_.add(diag::makeWarning("W3200", info.error().message));
                        continue;
                    }
                    const std::string shown = fp::relativeTo(lib, platform::toUtf8(m_.dir), kCaseInsensitive);
                    auto fail = [&](std::string code, std::string what, std::string_view built, std::string_view want) {
                        auto e = diag::makeError(std::move(code),
                                                 std::format("dependency '{}' ({}) was built with {} {} but config '{}' "
                                                             "uses {}",
                                                             port, shown, what, built, cfg.name, want));
                        e.loc = r.loc;
                        if (rid)
                            e.help.push_back(std::format("release_in_debug on '{}' only works for DLL dependencies; "
                                                         "remove it, or use [vcpkg] linkage = \"dynamic\"",
                                                         port));
                        else
                            e.help.push_back("rebuild the dependency for this configuration (vcpkg: check the triplet), "
                                             "or change the config's runtime");
                        return e;
                    };
                    for (const auto& rt : info->runtimes)
                        if (rt != wantRt) return fail("E3201", "runtime", rt, wantRt);
                    for (const auto& idl : info->iteratorDebugLevels)
                        if (idl != wantIdl)
                            return fail("E3202", "_ITERATOR_DEBUG_LEVEL", idl, "_ITERATOR_DEBUG_LEVEL " + wantIdl);
                    for (const auto m : info->machines)
                        if (wantMachine && m && m != wantMachine)
                            return fail("E3204", "machine type", std::format("0x{:x}", m),
                                        std::format("machine type 0x{:x}", wantMachine));
                    if (info->ltcg) {
                        auto w = diag::makeWarning("W3203",
                                                   std::format("dependency '{}' ({}) contains link-time code generation "
                                                               "(/GL) objects; the linker restarts with /LTCG and needs "
                                                               "the same toolset that compiled them",
                                                               port, shown));
                        w.loc = r.loc;
                        diags_.add(std::move(w));
                    }
                }
            }
    return std::nullopt;
}

std::optional<diag::Error> Builder::checkPackages(const ResolvedConfig&) const {
    for (const auto& t : m_.targets)
        for (const auto* list : {&t.packages, &t.publicPackages})
            for (const auto& r : *list) {
                if (pkgs_ && pkgs_->find(r.value)) continue;
                auto e = diag::makeError("E3114", std::format("package '{}' used by target '{}' was not resolved",
                                                              r.value, t.name.value));
                e.loc = r.loc;
                return e;
            }
    return std::nullopt;
}

const Exported& Builder::exported(std::size_t t) {
    if (exported_[t]) return *exported_[t];
    const auto& mt = m_.targets[t];
    Exported e;
    addUsage(mt, mt.publicUsage, e);
    addUsage(mt, mt.interfaceUsage, e);
    addPackages(mt.publicPackages, e);
    // Published generated headers: the gen dir joins the public includes.
    bool published = false;
    for (const auto& [path, pub] : genHeadersOf(mt))
        if (pub) e.genHeaders.push_back(path), published = true;
    for (const auto& g : mt.generates)
        if (g.publicHeaders && g.publicHeaders->value) published = true;
    if (published) e.includes.push_back({genDirOf(mt.name.value), false});
    for (const auto& d : mt.publicDeps) append(e, exported(index_.at(d.value)));
    exported_[t] = std::move(e);
    return *exported_[t];
}

void Builder::collectLinkItems(std::size_t t, std::vector<std::size_t>& seq, std::vector<std::string>& libs,
                               int depth) {
    // Emits the library itself, then what it propagates: through public deps
    // always, and through private deps too for static and object libraries
    // (their code is not linked yet). Shared libraries already contain their private deps.
    const auto& mt = m_.targets[t];
    seq.push_back(t);
    for (const auto& l : mt.publicUsage.linkLibraries) libs.push_back(l.value);
    for (const auto& l : mt.interfaceUsage.linkLibraries) libs.push_back(l.value);
    addPackageLinks(mt.publicPackages, libs);
    const bool unlinked = mt.type.value == mf::TargetType::Static || mt.type.value == mf::TargetType::Object;
    if (unlinked) {
        for (const auto& l : mt.privateUsage.linkLibraries) libs.push_back(l.value);
        addPackageLinks(mt.packages, libs);
    }
    if (depth > 1000) return;  // cycles are rejected earlier; belt and braces
    for (const auto& d : mt.publicDeps) collectLinkItems(index_.at(d.value), seq, libs, depth + 1);
    if (unlinked)
        for (const auto& d : mt.deps) collectLinkItems(index_.at(d.value), seq, libs, depth + 1);
}

void Builder::expandSources(const mf::Target& t, Target& out, std::set<std::string>& dirs, bool& ok) {
    fp::GlobOptions gopts;
    gopts.caseInsensitive = kCaseInsensitive;
    std::set<std::string> files;
    for (const auto& pat : t.sources) {
        const std::string norm = fp::normalizePath(pat.value);
        if (fp::isAbsolutePath(norm) || norm.starts_with("..")) {
            diag::Error e = diag::makeError(
                "E0311", std::format("sources pattern '{}' in [target.{}] must be relative to the project "
                                     "directory and stay inside it",
                                     pat.value, t.name.value));
            e.loc = pat.loc;
            diags_.add(std::move(e));
            ok = false;
            continue;
        }
        const std::string first = norm.substr(0, norm.find('/'));
        if (first == "out" || first == ".windhover") {
            diag::Error e = diag::makeError(
                "E0310", std::format("glob '{}' matches build outputs; declare generated files in "
                                     "[[generate]] instead",
                                     pat.value));
            e.loc = pat.loc;
            diags_.add(std::move(e));
            ok = false;
            continue;
        }
        auto r = fp::expandGlob(dirOf(t), norm, gopts);
        for (const auto& d : r.directories) dirs.insert(absDir(t, d));
        if (r.files.empty()) {
            diag::Error w = diag::makeWarning(
                "W0301", std::format("sources glob '{}' in [target.{}] matched no files", pat.value, t.name.value));
            w.loc = pat.loc;
            diags_.add(std::move(w));
        }
        for (auto& f : r.files) {
            bool excluded = false;
            for (const auto& ex : t.exclude)
                if (fp::globMatch(fp::normalizePath(ex.value), f, kCaseInsensitive)) excluded = true;
            if (!excluded) files.insert(std::move(f));
        }
    }
    for (const auto& f : files) {
        auto cls = classify(f);
        // The Microsoft ABI toolchains have no compiler for these.
        const bool gccOnly = cls && cls->first != tc::Language::C && cls->first != tc::Language::Cxx;
        if (!cls || (gccOnly && (tc_.family() == tc::Family::Msvc || tc_.family() == tc::Family::ClangCl))) {
            diag::Error e = diag::makeError(
                "E0312", cls ? std::format("[target.{}]: {} cannot compile '{}'", t.name.value, tc_.describe(), f)
                             : std::format("[target.{}]: '{}' has a file type windhover cannot compile yet",
                                     t.name.value, f));
            e.help.push_back("supported: .c, .cpp, .cc, .cxx, .cppm, .ixx, and with GCC and Clang .m, .mm, .S, .s (headers are allowed and ignored); "
                             "add it to `exclude` or narrow the glob");
            if (!t.sources.empty()) e.loc = t.sources.front().loc;
            diags_.add(std::move(e));
            ok = false;
            continue;
        }
        if (!cls->second) continue;
        // relPath is relative to the workspace root (object names, progress lines).
        std::string rel = t.origin ? t.origin->relDir + "/" + f : f;
        const bool noUnity = std::ranges::any_of(t.unityExclude, [&](const auto& ex) {
            return fp::globMatch(fp::normalizePath(ex.value), f, kCaseInsensitive);
        });
        out.sources.push_back(SourceFile{absDir(t, f), std::move(rel), cls->first, noUnity});
    }
}

std::vector<std::pair<std::string, bool>> Builder::genHeadersOf(const mf::Target& t) const {
    std::vector<std::pair<std::string, bool>> v;
    const std::string dir = genDirOf(t.name.value);
    for (const auto& g : t.generates) {
        const bool pub = g.publicHeaders && g.publicHeaders->value;
        if (g.runtimeDir) continue;  // read by the program, not by compiles
        for (const auto& o : g.outputs) {
            auto cls = classify(o.value);
            if (cls && cls->second) continue;  // compiled, not included
            v.emplace_back(fp::joinPath(dir, o.value), pub);
        }
    }
    return v;
}

void Builder::planGenerates(const mf::Target& mt, Target& t, bool& ok) {
    t.genDir = genDirOf(mt.name.value);
    std::map<std::string, std::string> writers;  // output -> step
    for (const auto& g : mt.generates) {
        GenerateAction ga;
        for (const auto& o : g.outputs) {
            const auto [it, fresh] = writers.emplace(fp::normalizePath(o.value), g.name.value);
            if (fresh) continue;
            diag::Error e = diag::makeError("E0607", std::format("[target.{}]: generate steps '{}' and '{}' both write '{}'",
                                                                 mt.name.value, it->second, g.name.value, o.value));
            e.loc = o.loc;
            e.help.push_back("give each step its own output; with for_each, use ${stem} or ${name} in 'outputs'");
            diags_.add(std::move(e));
            ok = false;
        }
        if (g.runtimeDir) ga.runtimeDir = fp::normalizePath(g.runtimeDir->value);
        ga.name = g.name.value;
        ga.restat = !g.restat || g.restat->value;
        ga.cacheable = g.cacheable && g.cacheable->value;
        auto decl = std::ranges::find_if(m_.tools, [&](const mf::ToolDecl& d) { return d.name.value == g.tool.value; });
        if (decl != m_.tools.end()) {
            for (const auto& name : decl->find) {
                if (auto p = platform::findOnPath(name.value)) {
                    ga.tool = fp::normalizePath(platform::toUtf8(*p));
                    break;
                }
            }
            if (ga.tool.empty()) {
                std::string names;
                for (const auto& n : decl->find) names += (names.empty() ? "" : ", ") + n.value;
                diag::Error e = diag::makeError(
                    "E0603", std::format("tool '{}' was not found on PATH (searched: {})", g.tool.value, names));
                e.loc = decl->name.loc;
                e.help.push_back("install it, or add its directory to PATH");
                diags_.add(std::move(e));
                ok = false;
                continue;
            }
            for (const auto& x : decl->extraInputs) ga.inputs.push_back(fp::joinPath(platform::toUtf8(m_.dir), x.value));
        }
        if (g.configure) {
            const auto& c = *g.configure;
            ga.tool = "__configure";
            ga.inputs.push_back(absDir(mt, c.templ.value));
            // The fingerprint reruns the checks when the compiler changes.
            // shortcut: new system headers or libraries do not; `wind clean` does.
            ga.args = {ga.inputs.back(), fp::joinPath(t.genDir + "/.new", g.outputs.front().value),
                       tc_.packageBuildInfo().cc, tc_.fingerprint().hash.hexPrefix(16)};
            for (const auto& f : tc_.platformFlags()) ga.args.push_back("-X" + f);
            for (const auto& [flag, list] : {std::pair{"-D", &c.defines}, std::pair{"-H", &c.checkHeaders},
                                             std::pair{"-F", &c.checkFunctions}, std::pair{"-L", &c.checkLibraries}})
                for (const auto& v : *list) ga.args.push_back(flag + v.value);
        }
        if (const auto host = hostTools_.find(g.tool.value); host != hostTools_.end() && decl == m_.tools.end()) ga.tool = host->second;
        // Other host_tool targets: argv[0] is filled in by the planner from the target's output.
        for (const auto& o : g.outputs) ga.outputs.push_back(fp::joinPath(t.genDir, o.value));
        for (const auto& a : g.args) {
            auto ph = mf::findPlaceholders(a.value);
            if (!ph) continue;  // rejected by the manifest
            std::string out;
            std::size_t last = 0;
            for (const auto& p : *ph) {
                out.append(a.value, last, p.begin - last);
                switch (p.kind) {
                    case mf::Placeholder::Kind::In: {
                        const std::string in = absDir(mt, p.value);
                        ga.inputs.push_back(in);
                        out += platform::toUtf8(platform::fromUtf8(in).make_preferred());
                        break;
                    }
                    case mf::Placeholder::Kind::Out:
                        out += platform::toUtf8(platform::fromUtf8(fp::joinPath(t.genDir + "/.new", p.value)).make_preferred());
                        break;
                    case mf::Placeholder::Kind::GenDir:
                        out += platform::toUtf8(platform::fromUtf8(t.genDir).make_preferred());
                        break;
                    case mf::Placeholder::Kind::Config: out += configBase(configName_); break;
                }
                last = p.end;
            }
            out.append(a.value, last);
            ga.args.push_back(std::move(out));
        }
        // Generated sources are compiled as part of the target.
        for (const auto& o : g.outputs) {
            auto cls = classify(o.value);
            if (cls && cls->second)
                t.sources.push_back(SourceFile{fp::joinPath(t.genDir, o.value),
                                               std::format("out/{}/gen/{}/{}", configName_, mt.name.value, o.value),
                                               cls->first});
        }
        t.generates.push_back(std::move(ga));
    }
}

const Builder::FileIncludes& Builder::includesOf(const std::string& path) {
    auto [it, isNew] = fileIncludes_.try_emplace(path);
    if (isNew)
        if (auto text = platform::readFile(platform::fromUtf8(path))) {
            it->second.standard = standardIncludes(*text);
            // libstdc++'s <execution> makes programs need TBB; <strstream> warns that it is deprecated.
            std::erase_if(it->second.standard, [](const std::string& h) { return h == "execution" || h == "strstream"; });
            it->second.other = projectIncludes(*text);
            it->second.macros = definedMacros(*text);
            const ScanTarget target = scanTargetOf(tc_, debugRuntime_);
            if (target.msvc) it->second.quietMacros = quietMacros(*text);
            it->second.definesLibraryMacro = definesLibraryMacro(*text, target);
        }
    return it->second;
}

// The standard headers a target's C++ sources include, themselves or through
// headers in the project's include folders (not those of packages).
Builder::StdHeaderScan Builder::scanStdHeaders(const Target& t) {
    StdHeaderScan out;
    std::vector<std::string> todo, macroFiles;
    std::set<std::string> seen;
    std::map<std::string, std::vector<std::string>> includers;
    for (const auto& src : t.sources)
        if (src.language == tc::Language::Cxx && seen.insert(src.path).second) todo.push_back(src.path);
    const auto exists = [&](const std::string& p) {
        const auto [it, isNew] = isFile_.try_emplace(p, false);
        if (isNew) {
            const auto st = platform::statFile(platform::fromUtf8(p));
            it->second = st.exists && !st.isDirectory;
        }
        return it->second;
    };
    std::string dirs;
    for (const auto& dir : t.compile.includes)
        if (!dir.external) dirs += dir.path + '\n';
    auto& resolved = resolved_[dirs];
    while (!todo.empty()) {
        const std::string path = std::move(todo.back());
        todo.pop_back();
        const FileIncludes& f = includesOf(path);
        out.headers.insert(f.standard.begin(), f.standard.end());
        out.quietMacros.insert(f.quietMacros.begin(), f.quietMacros.end());
        if (f.definesLibraryMacro) macroFiles.push_back(path);
        for (const auto& inc : f.other) {
            const auto [known, isNew] = resolved.try_emplace((inc.quoted ? path.substr(0, path.find_last_of('/')) : "") + '\n' + inc.name);
            std::string& found = known->second;
            if (isNew && inc.quoted)
                if (auto p = fp::joinPath(path.substr(0, path.find_last_of('/')), inc.name); exists(p)) found = std::move(p);
            for (std::size_t i = 0; isNew && found.empty() && i < t.compile.includes.size(); ++i)
                if (const auto& dir = t.compile.includes[i]; !dir.external)
                    if (auto p = fp::joinPath(dir.path, inc.name); exists(p)) found = std::move(p);
            if (found.empty()) continue;
            includers[found].push_back(path);
            if (seen.insert(found).second) todo.push_back(found);
        }
    }
    if (!macroFiles.empty()) {
        // Again, now that all macros are known: the line may depend on an option
        // that is off (#ifdef MYLIB_LEAK_CHECK).
        std::set<std::uint64_t> macros;
        for (const auto& path : seen) macros.insert(includesOf(path).macros.begin(), includesOf(path).macros.end());
        for (const auto& d : t.compile.defines) macros.insert(macroId(std::string_view(d).substr(0, d.find('='))));
        ScanTarget target = scanTargetOf(tc_, debugRuntime_);
        target.macros = &macros;
        std::erase_if(macroFiles, [&](const std::string& path) {
            const auto text = platform::readFile(platform::fromUtf8(path));
            return text && !definesLibraryMacro(*text, target);
        });
        out.needMacroFirst.insert(macroFiles.begin(), macroFiles.end());
    }
    while (!macroFiles.empty()) {
        const std::string path = std::move(macroFiles.back());
        macroFiles.pop_back();
        for (const auto& by : includers[path])
            if (out.needMacroFirst.insert(by).second) macroFiles.push_back(by);
    }
    return out;
}

// [defaults] std_pch, for targets without a precompiled header of their own.
bool Builder::wantsDefaultStdPch(const mf::Target& mt, const Target& t) const {
    const auto& defs = defaultsOf(mt);
    return defs.stdPch && defs.stdPch->value && !mt.pchReuseFrom && !t.importStd;
}

Result<ProjectModel> Builder::run(std::string_view configName) {
    auto cfg = resolveConfig(m_, configName);
    if (!cfg) return std::unexpected(cfg.error());
    configName_ = std::string(configName);
    if (auto e = applyReleaseInDebug(*cfg)) {
        diags_.add(*e);
        return std::unexpected(*e);
    }
    debugRuntime_ = cfg->runtime == mf::Runtime::DynamicDebug || cfg->runtime == mf::Runtime::StaticDebug;
    if (auto e = checkPackages(*cfg)) {
        diags_.add(*e);
        return std::unexpected(*e);
    }
    if (auto e = checkLibraryCompat(*cfg)) {
        diags_.add(*e);
        return std::unexpected(*e);
    }

    for (std::size_t i = 0; i < m_.targets.size(); ++i) index_[m_.targets[i].name.value] = i;
    exported_.assign(m_.targets.size(), std::nullopt);
    if (auto cyc = checkCycles()) {
        diags_.add(*cyc);
        return std::unexpected(*cyc);
    }

    // Topological order (dependencies first), stable by declaration order.
    std::vector<std::size_t> order;
    std::vector<int> state(m_.targets.size(), 0);
    auto topo = [&](auto&& self, std::size_t i) -> void {
        if (state[i]) return;
        state[i] = 1;
        for (const auto* d : edgesOf(m_.targets[i])) self(self, index_.at(d->value));
        order.push_back(i);
    };
    for (std::size_t i = 0; i < m_.targets.size(); ++i) topo(topo, i);
    std::vector<TargetId> idOf(m_.targets.size());
    for (std::size_t k = 0; k < order.size(); ++k) idOf[order[k]] = TargetId{static_cast<std::uint32_t>(k)};

    ProjectModel pm;
    pm.projectName = m_.project.name.value;
    pm.root = m_.dir;
    pm.config = *cfg;
    std::set<std::string> dirs;
    bool ok = true;

    const bool posix = !tc_.naming().hasImportLibs;
    tc::Lto lto = conv(cfg->lto);
    if (lto != tc::Lto::Off && !tc_.supportsLto()) {
        diag::warn("lto is off: no linker here reads the LTO objects of {}; install {} and run "
                   "`wind --refresh-toolchain build`, or choose another compiler with [toolchain] prefer", tc_.describe(),
                   tc_.family() == tc::Family::Gcc ? "GNU ld" : "the lld of the same LLVM version");
        lto = tc::Lto::Off;
    }
    if (pm.config.fastCodegen && (cfg->optimize != mf::Optimize::None || cfg->debugInfo != mf::DebugInfo::None)) {
        diag::warn("codegen = \"fast\" is off in '{}': it needs optimize = \"none\" and debug_info = \"none\"", cfg->name);
        pm.config.fastCodegen = false;
    }
    if (pm.config.fastCodegen && !tc_.supportsFastCodegen()) {
        diag::verbose("codegen = \"fast\" is not used: only Windhover Clang on Linux has it, not {}", tc_.describe());
        pm.config.fastCodegen = false;
    }
    if (pm.config.functionEdits && (cfg->optimize != mf::Optimize::None || pm.config.fastCodegen)) {
        diag::warn("function_edits is off in '{}': it needs optimize = \"none\" and the standard code generator", cfg->name);
        pm.config.functionEdits = false;
    }
    if (pm.config.functionEdits && tc_.editPlugin().empty()) {
        diag::verbose("function_edits is not used: only Windhover Clang on Linux has it, not {}", tc_.describe());
        pm.config.functionEdits = false;
    }
    const tc::Platform platform = tc_.platform();
    if (pm.config.componentAuto) {
        // Only on Linux and the like. On Windows each DLL would have its own copy of a header's static
        // variables and inline functions, so code that compares their addresses would go wrong unnoticed
        // (abseil's type ids do), and on a Mac nothing tells that an interface stayed the same. A build checks that the
        // programs find every symbol (exec::programsFindSymbols), which needs the loader of this machine.
        const bool works = platform.format == tc::ObjectFormat::Elf && platform.name.empty() && lto == tc::Lto::Off;
        pm.config.component = pm.config.componentAuto = works && !keepStatic_ && manyUseOneLibrary();
    }
    if (pm.config.component && (!platform.sharedLibraries() || platform.os == "android")) {
        // Android: every library would carry a C++ library of its own.
        diag::warn("link_mode = \"component\" does not work for {}; static libraries stay static", platform.name.empty() ? platform.os : platform.name);
        pm.config.component = false;
    }
    if (pm.config.component && !posix) {
        // The exports are read from the objects, which hold no symbols with
        // LTO; and with a static runtime each DLL has a heap of its own.
        const bool ownHeap = cfg->runtime == mf::Runtime::Static || cfg->runtime == mf::Runtime::StaticDebug;
        if (lto != tc::Lto::Off || ownHeap) {
            diag::warn("link_mode = \"component\" does not work with {} on Windows; static libraries stay static",
                       ownHeap ? "a static runtime" : "lto");
            pm.config.component = false;
        }
    }

    std::vector<std::size_t> defaultStdPch;  // targets whose PCH comes from [defaults] std_pch
    for (std::size_t k = 0; k < order.size(); ++k) {
        const std::size_t i = order[k];
        const auto& mt = m_.targets[i];
        Target t;
        t.id = idOf[i];
        t.name = mt.name.value;
        t.loc = mt.name.loc;
        t.kind = mt.type.value == mf::TargetType::Static   ? TargetKind::StaticLibrary
                 : mt.type.value == mf::TargetType::Shared ? TargetKind::SharedLibrary
                 : mt.type.value == mf::TargetType::Object ? TargetKind::ObjectLibrary
                                                           : TargetKind::Executable;
        if (mt.type.value == mf::TargetType::Test) {
            TestSpec ts;
            ts.workingDir = fp::normalizePath(platform::toUtf8(dirOf(mt)));
            if (mt.test) {
                for (const auto& a : mt.test->args) ts.args.push_back(a.value);
                for (const auto& l : mt.test->labels) ts.labels.push_back(l.value);
                if (mt.test->timeout) ts.timeoutSeconds = mt.test->timeout->value;
                if (mt.test->workingDir) ts.workingDir = absDir(mt, mt.test->workingDir->value);
                ts.parallelCases = mt.test->parallelCases;
                if (mt.test->inputs) {
                    ts.inputs.emplace();
                    for (const auto& input : *mt.test->inputs) ts.inputs->push_back(absDir(mt, input.value));
                }
            }
            t.test = std::move(ts);
        }
        t.outputName = mt.outputName ? mt.outputName->value : mt.name.value;
        expandSources(mt, t, dirs, ok);
        planGenerates(mt, t, ok);
        // Component builds (Doc 19 P8). link.exe cannot make a DLL of no objects.
        if (pm.config.component && t.kind == TargetKind::StaticLibrary && (posix || !t.sources.empty())) {
            t.kind = TargetKind::SharedLibrary;
            // MinGW's linker exports everything by itself.
            t.exportAll = tc_.family() == tc::Family::Msvc || tc_.family() == tc::Family::ClangCl;
            t.componentLibrary = true;
        }
        for (std::size_t g = 0; g < t.generates.size() && g < mt.generates.size(); ++g)
            if (isToolTarget(mt.generates[g].tool.value))
                t.generates[g].toolTarget = idOf[index_.at(mt.generates[g].tool.value)];

        // Effective usage = own private + own public + exported(deps ∪ public_deps).
        Exported eff;
        addUsage(mt, mt.privateUsage, eff);
        addUsage(mt, mt.publicUsage, eff);
        addPackages(mt.packages, eff);
        addPackages(mt.publicPackages, eff);
        if (!mt.generates.empty()) eff.includes.push_back({t.genDir, false});
        for (const auto& [path, pub] : genHeadersOf(mt)) eff.genHeaders.push_back(path);
        for (const auto* list : {&mt.publicDeps, &mt.deps})
            for (const auto& d : *list) {
                const std::size_t j = index_.at(d.value);
                append(eff, exported(j));
                t.directDeps.push_back(idOf[j]);
            }

        auto& c = t.compile;
        const auto& cxxStd = mt.origin ? mt.origin->cxxStd : m_.project.cxxStd;
        const auto& cStd = mt.origin ? mt.origin->cStd : m_.project.cStd;
        c.cxxStd = cxxStd ? conv(cxxStd->value) : tc::CxxStd::Cxx20;
        if (cStd) c.cStd = conv(cStd->value);
        if (mt.importStd && mt.importStd->value) {
            if (c.cxxStd < tc::CxxStd::Cxx23) {
                diag::Error e = diag::makeError(
                    "E0426", std::format("[target.{}] sets import_std, which needs C++23 or later", t.name));
                e.loc = mt.importStd->loc;
                e.help.push_back("set cxx_std = \"c++23\" in [project]");
                diags_.add(std::move(e));
                ok = false;
            } else {
                t.importStd = true;
            }
        }
        const auto& defs = defaultsOf(mt);
        c.optimize = conv(cfg->optimize);
        c.debugInfo = conv(cfg->debugInfo);
        c.runtime = conv(cfg->runtime);
        c.lto = lto;
        c.fastCodegen = pm.config.fastCodegen;
        // With LTO the link writes the code and its debug info: no .dwo to split off.
        if (lto != tc::Lto::Off && c.debugInfo == tc::DebugInfo::Split) c.debugInfo = tc::DebugInfo::Embedded;
        c.deterministic = cfg->determinism == mf::Determinism::Strict;
        c.warnings = defs.warnings ? conv(defs.warnings->value) : tc::Warnings::Default;
        c.warningsAsErrors = defs.warningsAsErrors && defs.warningsAsErrors->value;
        c.exceptions = !defs.exceptions || defs.exceptions->value;
        c.rtti = !defs.rtti || defs.rtti->value;
        c.conformance = !defs.conformance || defs.conformance->value == mf::Conformance::On ||
                        (defs.conformance->value == mf::Conformance::ClangCl && tc_.family() == tc::Family::ClangCl);
        c.utf8 = !defs.utf8 || defs.utf8->value;
        // Programs too when not optimizing: then they share precompiled headers and
        // objects with the libraries, and the code is hardly slower.
        c.positionIndependent = posix && (t.kind != TargetKind::Executable || cfg->optimize == manifest::Optimize::None);
        // Precedence (lower first): config defines, then the target's own and propagated ones.
        c.defines = cfg->defines;
        c.defines.insert(c.defines.end(), eff.defines.begin(), eff.defines.end());
        dedup(c.defines, false);
        c.includes = eff.includes;
        dedup(c.includes, true);
        t.genHeaderDeps = eff.genHeaders;
        dedup(t.genHeaderDeps, true);
        c.extraFlags = eff.compileOptions;
        dedup(c.extraFlags, false);

        if (t.kind != TargetKind::StaticLibrary && t.kind != TargetKind::ObjectLibrary) {
            auto& l = t.link;
            l.kind = t.kind == TargetKind::SharedLibrary ? tc::BinaryKind::SharedLibrary : tc::BinaryKind::Executable;
            l.optimize = c.optimize;
            l.debugInfo = c.debugInfo;
            l.runtime = c.runtime;
            l.lto = c.lto;
            l.deterministic = c.deterministic;
            l.subsystem = mt.subsystem && mt.subsystem->value == mf::Subsystem::Windows ? tc::Subsystem::Windows
                                                                                       : tc::Subsystem::Console;
            l.extraFlags = eff.linkOptions;
            dedup(l.extraFlags, false);
            // A static library may use what only the program has, as on Linux.
            if (t.componentLibrary && platform.apple()) l.extraFlags.insert(l.extraFlags.end(), {"-undefined", "dynamic_lookup"});

            std::vector<std::size_t> seq;
            std::vector<std::string> libs;
            binDirs_.clear();
            for (const auto& lib : mt.privateUsage.linkLibraries) libs.push_back(lib.value);
            for (const auto& lib : mt.publicUsage.linkLibraries) libs.push_back(lib.value);
            addPackageLinks(mt.packages, libs);
            addPackageLinks(mt.publicPackages, libs);
            for (const auto* list : {&mt.publicDeps, &mt.deps})
                for (const auto& d : *list) collectLinkItems(index_.at(d.value), seq, libs, 0);
            // Keep the last occurrence: each library ends up after everything that needs it.
            std::vector<TargetId> ids;
            for (auto s : seq) ids.push_back(idOf[s]);
            dedup(ids, false);
            t.linkDeps = std::move(ids);
            dedup(libs, false);
            t.linkLibraries = std::move(libs);
            if (tc_.naming().hasImportLibs) {
                t.runtimeSearchDirs = binDirs_;
                for (auto& dir : tc_.runtimeDllDirs()) t.runtimeSearchDirs.push_back(std::move(dir));
            }
        }
        if (mt.pch) {
            const std::string header = absDir(mt, mt.pch->value);
            if (!platform::statFile(platform::fromUtf8(header)).exists) {
                diag::Error e = diag::makeError("E0314", std::format("[target.{}] pch '{}' does not exist", t.name, mt.pch->value));
                e.loc = mt.pch->loc;
                e.help.push_back("the path is relative to the directory of the manifest that declares the target");
                diags_.add(std::move(e));
                ok = false;
            } else {
                t.pch = Target::Pch{header, t.id, {}};
            }
        } else if (mt.stdPch ? mt.stdPch->value : wantsDefaultStdPch(mt, t)) {
            // The standard headers the sources include now. A header added
            // later without a replan is only a missed speedup: sources still
            // include what they use.
            const StdHeaderScan scan = scanStdHeaders(t);
            if (!scan.headers.empty()) t.pch = Target::Pch{"", t.id, {scan.headers.begin(), scan.headers.end()}, {scan.quietMacros.begin(), scan.quietMacros.end()}};
            if (t.pch && !mt.stdPch) {
                for (auto& src : t.sources) src.pchExcluded = scan.needMacroFirst.contains(src.path);
                defaultStdPch.push_back(k);
            }
        }
        pm.targets.push_back(std::move(t));
    }
    if (lto != tc::Lto::Off && !cfg->ltoTests && tc_.supportsFatLto()) linkTestsWithoutLto(pm);
    findModules(pm);
    // [defaults] std_pch applies where the PCH pays for itself. Targets share one,
    // so all their sources count.
    {
        constexpr std::ptrdiff_t kMinSources = 4;
        const auto sourcesOf = [&](std::size_t k) {
            return std::ranges::count_if(pm.targets[k].sources, [](const SourceFile& s) {
                return s.language == tc::Language::Cxx && !s.pchExcluded;
            });
        };
        std::ptrdiff_t total = 0;
        for (const auto k : defaultStdPch) total += sourcesOf(k);
        for (const auto k : defaultStdPch)
            if (sourcesOf(k) == 0 || total < kMinSources) pm.targets[k].pch.reset();
    }
    // project_pch extends std_pch; the caller chooses the headers (chooseProjectPchs).
    // Unity chunks already read shared headers once, and a source that imports
    // std must not get the same declarations from headers.
    for (std::size_t k = 0; k < order.size(); ++k) {
        const auto& mt = m_.targets[order[k]];
        const auto& on = mt.projectPch ? mt.projectPch : defaultsOf(mt).projectPch;
        auto& t = pm.targets[k];
        t.projectPch = on && on->value && t.pch && t.pch->header.empty() && !t.importStd && !cfg->unity;
    }
    // pch_reuse_from: the other target's PCH, if the compile flags match (Doc 8 §8.6).
    for (std::size_t k = 0; k < order.size(); ++k) {
        const auto& mt = m_.targets[order[k]];
        if (!mt.pchReuseFrom || mt.pch) continue;
        auto& t = pm.targets[k];
        const auto it = index_.find(mt.pchReuseFrom->value);
        if (it == index_.end()) continue;
        const auto& owner = *std::ranges::find_if(pm.targets, [&](const Target& x) { return x.id == idOf[it->second]; });
        if (!owner.pch) continue;  // E0314 or E0423 already reported
        tc::CompileOptions ownerOptions = owner.compile;
        if (tc_.supportsFatLto()) ownerOptions.lto = t.compile.lto;  // a precompiled header does not depend on it there
        if (const auto diff = t.compile.differencesFrom(ownerOptions); !diff.empty()) {
            diag::Error e = diag::makeError(
                "E0424", std::format("target '{}' cannot reuse the precompiled header of '{}': their compile flags differ",
                                     t.name, owner.name));
            e.loc = mt.pchReuseFrom->loc;
            std::string list;
            for (const auto& x : diff) list += (list.empty() ? "" : ", ") + x;
            e.notes.push_back("different: " + list);
            e.notes.push_back("a precompiled header only works with the exact flags, defines and include folders it was built with");
            e.help.push_back(std::format("give '{}' its own pch, or make the usage of both targets the same", t.name));
            diags_.add(std::move(e));
            ok = false;
            continue;
        }
        t.pch = owner.pch;
    }
    pm.globDirs.assign(dirs.begin(), dirs.end());
    if (pkgs_) pm.packagesKey = pkgs_->key;
    if (m_.cache && m_.cache->backend && m_.cache->backend->value == mf::CacheBackend::Windhover) {
        pm.ownCache = true;
        if (m_.cache->remote) {
            pm.cacheRemote = m_.cache->remote->value;
            pm.cacheRemoteWritable = cacheRemoteWritable(m_.cache->mode ? m_.cache->mode->value : mf::CacheMode::Auto);
        }
        // Portable keys need the compiler to write root-relative paths. GCC and
        // Clang have -ffile-prefix-map, MSVC /d1trimfile (and exec/objects).
        const bool want = m_.cache->portable ? m_.cache->portable->value : m_.cache->remote.has_value();
        const bool canMap = tc_.family() == tc::Family::Gcc || tc_.family() == tc::Family::Clang || tc_.family() == tc::Family::Msvc;
        if (want && canMap) {
            pm.cachePortable = true;
            const std::string rootText = fp::normalizePath(platform::toUtf8(pm.root));
            for (auto& t : pm.targets) t.compile.pathMapRoot = t.link.pathMapRoot = rootText;
        } else if (want && m_.cache->portable) {
            diag::Error e = diag::makeError(
                "E3006", std::format("[cache] portable = true, but {} has no reliable path mapping yet", tc::toString(tc_.family())));
            e.loc = m_.cache->portable->loc;
            e.help.push_back("remove portable, or build every checkout at the same path (e.g. a subst drive)");
            diags_.add(std::move(e));
            ok = false;
        } else if (want) {
            diag::Error w = diag::makeWarning(
                "W0302", std::format("cache keys stay absolute with {}: only checkouts at the same path share remote entries",
                                     tc::toString(tc_.family())));
            w.loc = m_.cache->remote->loc;
            w.help.push_back("build every checkout at the same path (e.g. a subst drive), or set portable = false to silence this");
            diags_.add(std::move(w));
        }
    } else if (m_.cache && m_.cache->backend && m_.cache->backend->value != mf::CacheBackend::None) {
        // Doc 12 M3: a compiler cache as launcher until windhover has its own.
        const auto& c = *m_.cache;
        const std::string name(mf::toString(c.backend->value));
        std::optional<std::filesystem::path> prog;
        if (c.program) {
            std::filesystem::path p = platform::fromUtf8(c.program->value);
            if (p.is_relative()) p = m_.dir / p;
            if (platform::statFile(p).exists) prog = p;
        } else {
            prog = platform::findOnPath(name);
        }
        if (!prog) {
            auto e = diag::makeError("E0801", c.program ? std::format("[cache] program '{}' does not exist", c.program->value)
                                                        : std::format("[cache] backend '{}' was not found on PATH", name));
            e.loc = c.program ? c.program->loc : c.backend->loc;
            e.help.push_back(std::format("install {} or set backend = \"none\"", name));
            diags_.add(e);
            return std::unexpected(e);
        }
        pm.compilerLauncher = fp::normalizePath(platform::toUtf8(*prog));
        pm.launcherEnv = cacheEnvironment(c, pm.root, cacheRemoteWritable(c.mode ? c.mode->value : mf::CacheMode::Auto));
    }
    if (!ok) {
        for (const auto& e : diags_.items())
            if (e.severity == diag::Severity::Error) return std::unexpected(e);
    }
    return pm;
}

}  // namespace

bool cacheRemoteWritable(mf::CacheMode mode) {
    if (auto o = platform::getEnv("WINDHOVER_CACHE_MODE")) {
        if (*o == "read-write") return true;
        if (*o == "read-only") return false;
    }
    if (mode != mf::CacheMode::Auto) return mode == mf::CacheMode::ReadWrite;
    for (const char* v : {"CI", "TF_BUILD", "JENKINS_URL"}) {
        auto e = platform::getEnv(v);
        if (e && !e->empty() && *e != "false" && *e != "0") return true;
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> cacheEnvironment(const mf::CacheSettings& c,
                                                                  const std::filesystem::path& root, bool writable) {
    std::vector<std::pair<std::string, std::string>> env;
    if (!c.remote || !c.backend) return env;
    const std::string& url = c.remote->value;
    const auto sep = url.find("://");
    if (sep == std::string::npos) return env;
    const std::string scheme = url.substr(0, sep);
    const std::string rest = url.substr(sep + 3);
    const std::string base = platform::toUtf8(root.lexically_normal());
    // "bucket/some/prefix" -> {"bucket", "some/prefix"}
    const auto split = [&]() -> std::pair<std::string, std::string> {
        const auto slash = rest.find('/');
        if (slash == std::string::npos) return {rest, ""};
        std::string prefix = rest.substr(slash + 1);
        while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
        return {rest.substr(0, slash), prefix};
    };
    if (c.backend->value == mf::CacheBackend::Sccache) {
        const std::string rw = writable ? "READ_WRITE" : "READ_ONLY";
        const auto bucket = [&](const char* bucketVar, const char* prefixVar, const char* rwVar) {
            auto [b, p] = split();
            env.emplace_back(bucketVar, b);
            if (!p.empty()) env.emplace_back(prefixVar, p);
            env.emplace_back(rwVar, rw);
        };
        if (scheme == "s3") bucket("SCCACHE_BUCKET", "SCCACHE_S3_KEY_PREFIX", "SCCACHE_S3_RW_MODE");
        else if (scheme == "gs") bucket("SCCACHE_GCS_BUCKET", "SCCACHE_GCS_KEY_PREFIX", "SCCACHE_GCS_RW_MODE");
        else if (scheme == "azblob")
            bucket("SCCACHE_AZURE_BLOB_CONTAINER", "SCCACHE_AZURE_KEY_PREFIX", "SCCACHE_AZURE_RW_MODE");
        else if (scheme == "redis" || scheme == "rediss") {
            env.emplace_back("SCCACHE_REDIS_ENDPOINT", url);
            env.emplace_back("SCCACHE_REDIS_RW_MODE", rw);
        } else if (scheme == "http" || scheme == "https") {
            env.emplace_back("SCCACHE_WEBDAV_ENDPOINT", url);
            env.emplace_back("SCCACHE_WEBDAV_RW_MODE", rw);
        }
        env.emplace_back("SCCACHE_BASEDIRS", base);
    } else if (c.backend->value == mf::CacheBackend::Ccache) {
        env.emplace_back("CCACHE_REMOTE_STORAGE", writable ? url : url + " read-only");
        env.emplace_back("CCACHE_BASEDIR", base);
    }
    std::ranges::sort(env);
    return env;
}

std::vector<std::string> configNames(const mf::Manifest& m) {
    std::vector<std::string> names;
    for (const auto& c : m.configs) names.push_back(c.name.value);
    for (const char* b : {"debug", "release"})
        if (std::ranges::find(names, b) == names.end()) names.emplace_back(b);
    return names;
}

std::string_view configBase(std::string_view name) noexcept { return name.substr(name.find_last_of('/') + 1); }
std::string_view configPlatform(std::string_view name) noexcept {
    const auto slash = name.find_last_of('/');
    return slash == std::string_view::npos || name.substr(0, slash) == kTunePlatform ? std::string_view() : name.substr(0, slash);
}

Result<ResolvedConfig> resolveConfig(const mf::Manifest& m, std::string_view fullName) {
    const std::string_view name = configBase(fullName);
    const auto names = configNames(m);
    if (std::ranges::find(names, name) == names.end()) {
        diag::Error e = diag::makeError("E0107", std::format("unknown config '{}'", name));
        std::string list;
        for (const auto& n : names) list += (list.empty() ? "" : ", ") + n;
        e.notes.push_back("available configs: " + list);
        if (auto d = diag::didYouMean(name, names)) e.help.push_back(std::format("did you mean '{}'?", *d));
        return std::unexpected(std::move(e));
    }
    // Chain from the root ancestor down to `name` (inheritance cycles were rejected by the manifest).
    std::vector<const mf::Config*> chain;
    std::string cur(name);
    for (int guard = 0; guard < 64; ++guard) {
        auto it = std::ranges::find_if(m.configs, [&](const mf::Config& c) { return c.name.value == cur; });
        if (it == m.configs.end()) break;
        chain.push_back(&*it);
        if (!it->inherits || it->inherits->value == cur) break;
        cur = it->inherits->value;
    }
    std::ranges::reverse(chain);
    // The base is the built-in definition of the root of the chain (or debug defaults).
    ResolvedConfig rc = builtin(chain.empty() ? name : std::string_view(chain.front()->name.value));
    if (!chain.empty() && chain.front()->inherits) rc = builtin(chain.front()->inherits->value);
    for (const auto* c : chain) {
        if (c->optimize) rc.optimize = c->optimize->value;
        if (c->debugInfo) rc.debugInfo = c->debugInfo->value;
        if (c->runtime) rc.runtime = c->runtime->value;
        if (c->determinism) rc.determinism = c->determinism->value;
        for (const auto& d : c->defines) rc.defines.push_back(d.value);
        if (c->lto) rc.lto = c->lto->value;
        if (c->linkMode) {
            rc.component = c->linkMode->value == mf::LinkMode::Component;
            rc.componentAuto = c->linkMode->value == mf::LinkMode::Auto;
        }
        if (c->ltoTests) rc.ltoTests = c->ltoTests->value;
        if (c->codegen) rc.fastCodegen = c->codegen->value == mf::Codegen::Fast;
        if (c->functionEdits) rc.functionEdits = c->functionEdits->value;
        if (c->unity) {
            if (c->unity->enabled) rc.unity = c->unity->enabled->value;
            if (c->unity->batch) rc.unityBatch = static_cast<unsigned>(c->unity->batch->value);
        }
    }
    rc.name = std::string(fullName);
    return rc;
}

mf::CfgContext cfgContext(const ResolvedConfig& cfg, const tc::Toolchain& tc) {
    mf::CfgContext ctx;
    const tc::Platform platform = tc.platform();
    ctx.os = platform.os;
    ctx.arch = platform.arch;
    ctx.config = std::string(configBase(cfg.name));
    ctx.toolchain = std::string(tc::toString(tc.family()));
    ctx.debugAssertions =
        cfg.runtime == mf::Runtime::DynamicDebug || cfg.runtime == mf::Runtime::StaticDebug;
    return ctx;
}

// Replaces every for_each step by one step per matching file. Returns the
// folders listed (absolute): a file added there changes the plan.
static std::set<std::string> expandForEach(mf::Manifest& m, diag::Diagnostics& diags) {
    std::set<std::string> listed;
    for (auto& t : m.targets) {
        if (std::ranges::all_of(t.generates, [](const auto& g) { return g.forEach.empty(); })) continue;
        const std::filesystem::path& dir = t.origin ? t.origin->dir : m.dir;
        std::vector<mf::GenerateStep> steps;
        for (const auto& g : t.generates) {
            if (g.forEach.empty()) {
                steps.push_back(g);
                continue;
            }
            fp::GlobOptions gopts;
            gopts.caseInsensitive = kCaseInsensitive;
            std::set<std::string> files;
            for (const auto& pat : g.forEach) {
                auto r = fp::expandGlob(dir, fp::normalizePath(pat.value), gopts);
                for (const auto& d : r.directories) listed.insert(fp::joinPath(platform::toUtf8(dir), d));
                files.insert(r.files.begin(), r.files.end());
                if (r.files.empty()) {
                    auto w = diag::makeWarning("W0301", std::format("for_each glob '{}' of generate step '{}' in [target.{}] matched no files",
                                                                    pat.value, g.name.value, t.name.value));
                    w.loc = pat.loc;
                    diags.add(std::move(w));
                }
            }
            for (const auto& f : files) steps.push_back(mf::instantiate(g, f));
        }
        t.generates = std::move(steps);
    }
    return listed;
}

Result<ProjectModel> buildModel(const mf::Manifest& m, const tc::Toolchain& tc, std::string_view configName,
                                diag::Diagnostics& diags, const pkg::PackageSet* packages, bool keepStatic) {
    auto cfg = resolveConfig(m, configName);
    if (!cfg) return std::unexpected(cfg.error());
    const mf::CfgContext ctx = cfgContext(*cfg, tc);
    // Apply [[when]] blocks to a copy; the rest of the pipeline sees plain targets.
    mf::Manifest applied = m;
    std::optional<diag::Error> firstError;
    for (auto& t : applied.targets) {
        if (t.whens.empty()) continue;
        auto r = mf::applyWhens(t, ctx);
        if (!r) {
            if (!firstError) firstError = r.error();
            diags.add(std::move(r.error()));
            continue;
        }
        t = std::move(*r);
    }
    if (firstError) return std::unexpected(std::move(*firstError));
    // As CMake does where there are no shared libraries.
    if (!tc.platform().sharedLibraries())
        for (auto& t : applied.targets)
            if (t.type.value == mf::TargetType::Shared) t.type.value = mf::TargetType::Static;
    std::map<std::string, std::string> hostTools;
    if (!configPlatform(configName).empty()) {
        // They run here, so the build for this machine makes them.
#ifdef _WIN32
        constexpr std::string_view kExe = ".exe";
#else
        constexpr std::string_view kExe = "";
#endif
        std::erase_if(applied.targets, [&](const mf::Target& t) {
            if (!t.hostTool || !t.hostTool->value) return false;
            hostTools[t.name.value] = fp::joinPath(platform::toUtf8(m.dir), std::format("out/{}/bin/{}{}", configBase(configName),
                                                                                        t.outputName ? t.outputName->value : t.name.value, kExe));
            return true;
        });
    }
    const std::set<std::string> listed = expandForEach(applied, diags);
    Builder b(applied, tc, diags, packages);
    b.hostTools_ = std::move(hostTools);
    b.keepStatic_ = keepStatic;
    auto pm = b.run(configName);
    if (pm) {
        std::set<std::string> dirs(pm->globDirs.begin(), pm->globDirs.end());
        dirs.insert(listed.begin(), listed.end());
        pm->globDirs.assign(dirs.begin(), dirs.end());
    }
    return pm;
}

}  // namespace windhover::model
