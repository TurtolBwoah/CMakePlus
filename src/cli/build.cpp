// The build pipeline: resolve -> plan -> execute (Doc 3 §3.4).
#include "cli.hpp"

#include <windhover/cache/cache.hpp>

#include <windhover/diag/log.hpp>
#include <windhover/exec/ahead.hpp>
#include <windhover/exec/component.hpp>
#include <windhover/exec/helpers.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/exec/prepass.hpp>
#include <windhover/exec/shared_functions.hpp>
#include <windhover/export/export.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/model/model.hpp>
#include <windhover/model/project_pch.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>
#include <windhover/profile/profile.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <format>
#include <set>

namespace windhover::cli {

namespace fs = std::filesystem;

std::string& firstIndexedCode() {
    static std::string code;
    return code;
}

void Session::report(const diag::Error& e) const {
    diag::RenderOptions ro;
    ro.color = global.color;
    diag::write(diag::Stream::Err, diag::render(e, &sources, ro));
    if (firstIndexedCode().empty() && e.severity == diag::Severity::Error && diag::findCode(e.code))
        firstIndexedCode() = e.code;
}

void Session::report(const diag::Diagnostics& d) const {
    for (const auto& e : d.items()) report(e);
}

bool findRoot(Session& s, bool report) {
    std::error_code ec;
    fs::path dir = s.global.directory.empty() ? fs::current_path(ec) : fs::absolute(s.global.directory, ec);
    if (ec) {
        s.report(diag::makeError("", "cannot determine the current directory"));
        return false;
    }
    const fs::path start = dir;
    while (true) {
        if (manifest::hasManifest(dir)) break;
        if (!s.global.directory.empty() || !dir.has_parent_path() || dir.parent_path() == dir) {
            if (!report) return false;
            diag::Error e = diag::makeError(
                "E0006", std::format("no {} or {} found in '{}'{}", manifest::kManifestName, manifest::kScriptName, platform::toUtf8(start),
                                     s.global.directory.empty() ? " or any parent directory" : ""));
            if (platform::statFile(start / "CMakeLists.txt").exists)
                e.help.push_back("this is a CMake project: `wind import` writes a windhover.toml for it");
            else e.help.push_back("`wind new` starts a project here, and `wind new hello` one in a new folder");
            s.report(e);
            return false;
        }
        dir = dir.parent_path();
    }
    s.root = dir;
    // Inside a workspace member: the build happens at the workspace root.
    if (auto ws = manifest::findWorkspaceRoot(dir)) {
        s.memberDir = fp::relativeTo(fp::normalizePath(platform::toUtf8(dir)), fp::normalizePath(platform::toUtf8(*ws)),
#ifdef _WIN32
                                     true);
#else
                                     false);
#endif
        s.root = *ws;
        diag::verbose("workspace root: {} (member '{}')", platform::toUtf8(s.root), s.memberDir);
    }
    // The state of a project last built under a former name (Kestrel, CMake+), which holds its -D options.
    for (const char* old : {".kestrel", ".cmakeplus"})
        if (!fs::exists(s.root / ".windhover", ec)) fs::rename(s.root / old, s.root / ".windhover", ec);
    return true;
}

namespace {

fs::path optionsFile(const Session& s) { return s.root / ".windhover" / "options"; }

// Reports -D options that no script declares, and saves the others.
bool saveOptions(const Session& s, const manifest::ScriptInputs& inputs) {
    const auto& declared = s.manifest->options;
    std::vector<std::string> names;
    for (const auto& o : declared) names.push_back(o.name);
    bool ok = true;
    for (const auto& [name, value] : s.global.options) {
        if (std::ranges::find(names, name) != names.end()) continue;
        auto e = diag::makeError("E0907", std::format("this project has no option '{}'", name));
        if (auto d = diag::didYouMean(name, names)) e.withHelp(std::format("did you mean '{}'?", *d));
        e.withHelp(names.empty() ? std::format("options are declared in a {} script: option(\"{}\", false, \"what it does\")", manifest::kScriptName, name)
                                 : "`wind options` lists them");
        s.report(e);
        ok = false;
    }
    if (!ok || s.global.options.empty()) return ok;
    std::string text;
    for (const auto& [name, value] : inputs.options)
        if (std::ranges::find(names, name) != names.end()) text += name + "=" + value + "\n";
    std::error_code ec;
    fs::create_directories(optionsFile(s).parent_path(), ec);
    if (auto w = platform::writeIfChanged(optionsFile(s), text); !w) {
        s.report(w.error());
        return false;
    }
    return true;
}

}  // namespace

manifest::ScriptInputs scriptInputs(const Session& s) {
    manifest::ScriptInputs in;
    std::string target;
    if (s.manifest)
        for (const auto& p : s.manifest->platforms)
            if (p.name.value == s.platform && p.target) target = p.target->value;
    const auto system = toolchain::platformNamed(s.platform, target);
    in.os = system.os;
    in.arch = system.arch;
    if (auto text = platform::readFile(optionsFile(s))) {
        std::string_view rest = *text;
        while (!rest.empty()) {
            const auto line = rest.substr(0, rest.find('\n'));
            rest.remove_prefix(std::min(rest.size(), line.size() + 1));
            if (const auto eq = line.find('='); eq != std::string_view::npos) in.options[std::string(line.substr(0, eq))] = line.substr(eq + 1);
        }
    }
    for (const auto& [name, value] : s.global.options) {
        if (value.empty()) in.options.erase(name);
        else in.options[name] = value;
    }
    return in;
}

bool loadProject(Session& s) {
    if (!findRoot(s)) return false;
    diag::Diagnostics diags;
    std::vector<manifest::LoadedFile> files;
    const auto inputs = scriptInputs(s);
    s.manifest = manifest::loadWorkspace(s.root, diags, files, inputs);
    s.manifestText.clear();
    for (const auto& f : files) {
        s.sources.add(f.displayPath, f.text);
        s.manifestText += std::format("{}\n{}\n{}\n", f.displayPath, f.text.size(), f.text);
    }
    s.report(diags);
    if (!s.manifest) return false;
    s.manifestText += s.manifest->scriptOutput;
    return saveOptions(s, inputs);
}

std::vector<std::string> defaultTargets(const Session& s) {
    std::vector<std::string> out;
    const auto& m = *s.manifest;
    auto addMember = [&](std::string_view rel) {
        for (const auto& mem : m.members)
            if (mem.relDir == rel) out.insert(out.end(), mem.targets.begin(), mem.targets.end());
    };
    if (!s.memberDir.empty()) {
        addMember(s.memberDir);
    } else if (m.workspace && !m.workspace->defaultMembers.empty()) {
        for (const auto& t : m.targets)
            if (!t.origin) out.push_back(t.name.value);  // the root's own targets
        for (const auto& d : m.workspace->defaultMembers) addMember(fp::normalizePath(d.value));
    }
    return out;
}

namespace {

std::string versionString() { return WINDHOVER_VERSION; }

fs::path stateDir(const Session& s) { return s.root / ".windhover"; }

struct DirStamp {
    std::string path;
    std::int64_t mtime = 0;
};

std::vector<DirStamp> readGlobDirs(const fs::path& file) {
    std::vector<DirStamp> v;
    auto text = platform::readFile(file);
    if (!text) return v;
    std::string_view rest = *text;
    while (!rest.empty()) {
        auto nl = rest.find('\n');
        std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        if (line.empty()) continue;
        v.push_back({std::string(line), 0});
    }
    return v;
}

// Key of everything the planned graph depends on (other than file contents,
// which Ninja tracks): our version, the manifest bytes, the config, the
// toolchain fingerprint, and the mtimes of every directory a glob listed
// (adding or removing a file changes its directory's mtime).
fp::Hash256 inputsKey(const Session& s, const std::string& config, const toolchain::Toolchain& tc,
                      const std::vector<std::string>& globDirs, const fp::Hash256& packagesKey,
                      const std::string& compilerLauncher, const std::set<std::string>& unityIsolated,
                      bool timeTrace) {
    fp::Hasher h;
    h.field("windhover", versionString());
    h.field("time-trace", static_cast<std::uint64_t>(timeTrace));
    // The binary itself, so a rebuilt windhover (same version string) re-plans.
    if (auto self = platform::executablePath()) {
        const auto st = platform::statFile(*self);
        h.field("self", platform::toUtf8(*self));
        h.field("mtime", static_cast<std::uint64_t>(st.exists ? st.mtimeNs : -1));
    }
    h.field("manifest", s.manifestText);
    h.field("config", config);
    h.field("toolchain", tc.fingerprint().hash);
    for (const auto& [k, v] : tc.details()) h.field(k, v);  // the linkers, which the fingerprint leaves out
    h.field("packages", packagesKey);
    // [cache] remote: whether this machine writes depends on the environment (CI).
    h.field("cache-writable", static_cast<std::uint64_t>(model::cacheRemoteWritable(manifest::CacheMode::Auto)));
    if (!compilerLauncher.empty()) {
        // A removed or upgraded [cache] launcher re-plans (and reports E0801 if gone).
        const auto st = platform::statFile(platform::fromUtf8(compilerLauncher));
        h.field("launcher", compilerLauncher);
        h.field("mtime", static_cast<std::uint64_t>(st.exists ? st.mtimeNs : -1));
    }
    for (const auto& f : unityIsolated) h.field("isolated", f);
    for (const auto& d : globDirs) {
        const auto st = platform::statFile(platform::fromUtf8(d));
        h.field("dir", d);
        h.field("mtime", static_cast<std::uint64_t>(st.exists ? st.mtimeNs : -1));
    }
    return h.finish();
}

// ---- unity edit isolation (Doc 18 L5)
// Sources being worked on leave their unity chunk and compile on their own,
// so an edit recompiles one file instead of a chunk. "Being worked on" means
// edited since its chunk was last compiled, or (where git is available)
// different from HEAD. The set lives in out/<cfg>/unity-isolated.txt, so
// `wind clean` resets it, and it is part of the no-op key.

std::set<std::string> readIsolated(const fs::path& file) {
    std::set<std::string> out;
    if (auto text = platform::readFile(file)) {
        std::string_view v = *text;
        while (!v.empty()) {
            const auto nl = v.find('\n');
            if (auto line = v.substr(0, nl); !line.empty()) out.emplace(line);
            if (nl == std::string_view::npos) break;
            v.remove_prefix(nl + 1);
        }
    }
    return out;
}

// Unity members modified after their chunk's object was written.
std::set<std::string> editedUnityMembers(const graph::Graph& g) {
    std::set<std::string> out;
    for (const auto& a : g.actions()) {
        if (!a.unity || a.outputs.empty()) continue;
        const auto obj = platform::statFile(platform::fromUtf8(g.artifact(a.outputs.front()).path));
        if (!obj.exists) continue;
        for (auto id : a.implicitInputs) {
            const auto& art = g.artifact(id);
            if (art.kind != graph::ArtifactKind::Source) continue;
            const auto st = platform::statFile(platform::fromUtf8(art.path));
            if (st.exists && st.mtimeNs > obj.mtimeNs) out.insert(art.path);
        }
    }
    return out;
}

// Sources that did not compile together with others, one path per line. They
// compile on their own until `wind clean`.
fs::path unityUnsafeFile(const Session& s, const std::string& config) {
    return s.root / "out" / config / "unity-unsafe.txt";
}

// The same for sources that did not compile with a project PCH.
fs::path pchUnsafeFile(const Session& s, const std::string& config) {
    return s.root / "out" / config / "pch-unsafe.txt";
}

// `wind pgo`: optimized targets record a profile, or use the one there is.
bool applyProfile(const Session& s, const std::string& config, const toolchain::Toolchain& tc, model::ProjectModel& pm) {
    const fs::path file = profileFile(s, config);
    if (!s.recordProfile && !platform::statFile(file).exists) return true;
    if (!tc.supportsPgo()) {
        diag::verbose("{} is not used: {} cannot read it", platform::toUtf8(file.filename()), tc.describe());
        return true;
    }
    std::string used;
    if (!s.recordProfile) {
        const auto bytes = platform::readFile(file);
        if (!bytes) {
            s.report(bytes.error());
            return false;
        }
        // Compiled from a copy that is named by its content, so that another profile compiles again.
        const fs::path copy = s.root / "out" / config / "pgo" / (fp::hashBytes(*bytes).hexPrefix(16) + ".profdata");
        std::error_code ec;
        fs::create_directories(copy.parent_path(), ec);
        if (auto w = platform::writeIfChanged(copy, *bytes); !w) {
            s.report(w.error());
            return false;
        }
        used = fp::normalizePath(platform::toUtf8(fs::absolute(copy)));
    }
    for (auto& t : pm.targets) {
        t.link.recordProfile = s.recordProfile;
        if (t.compile.optimize == toolchain::Optimize::None) continue;
        t.compile.pgo = s.recordProfile ? toolchain::Pgo::Record : toolchain::Pgo::Use;
        t.compile.profile = used;
    }
    return true;
}

model::SharedFunctions readSharedFunctions(const Session& s, const std::string& config) {
    model::SharedFunctions f;
    if (const auto text = platform::readFile(sharedFunctionsFile(s, config))) {
        f.owned = graph::parseFunctions(*text);
        if (const auto kept = platform::readFile(keptFunctionsFile(s, config))) f.kept = graph::parseFunctions(*kept);
    }
    return f;
}

// Exists when the programs did not link with the shared libraries of link_mode = "auto".
fs::path componentUnsafeFile(const Session& s, const std::string& config) {
    return s.root / "out" / config / "component-unsafe.txt";
}
// Which headers project_pch precompiles for which sources.
fs::path projectPchFile(const Session& s, const std::string& config) {
    return s.root / "out" / config / "project-pch.txt";
}

model::ProjectPchState readProjectPchs(const Session& s, const std::string& config) {
    const auto text = platform::readFile(projectPchFile(s, config));
    return text ? model::ProjectPchState::parse(*text) : model::ProjectPchState();
}

bool hasProjectPch(const graph::Graph& g) {
    return std::ranges::any_of(g.actions(), [](const graph::Action& a) { return a.projectPch; });
}

// Whether an edit changed a line that the choice of project PCHs depends on
// (an #include or a macro).
bool projectPchsOutdated(const Session& s, const std::string& config, const Prepared& p, const std::vector<std::string>& changed) {
    if (changed.empty() || !hasProjectPch(*p.graph)) return false;
    const auto state = readProjectPchs(s, config);
    const auto target = model::scanTargetOf(*p.toolchain);
    return std::ranges::any_of(changed, [&](const std::string& f) {
        const auto it = state.files.find(f);
        if (it == state.files.end()) return false;
        const auto text = platform::readFile(platform::fromUtf8(f));
        return !text || model::scanFingerprint(model::scanHeader(*text, target)) != it->second;
    });
}

// Whether an edit changed what a source declares or imports as a C++20 module:
// the graph has edges for that.
bool modulesOutdated(const graph::Graph& g, const std::vector<std::string>& changed) {
    const auto& scans = g.meta().moduleScans;  // sorted
    return !scans.empty() && std::ranges::any_of(changed, [&](const std::string& f) {
        const auto it = std::ranges::lower_bound(scans, f, {}, &std::pair<std::string, std::string>::first);
        if (it == scans.end() || it->first != f) return false;
        const auto text = platform::readFile(platform::fromUtf8(f));
        return !text || model::scanModuleUnit(*text).text() != it->second;
    });
}

bool hasUnity(const graph::Graph& g) {
    return std::ranges::any_of(g.actions(), [](const graph::Action& a) { return a.unity; });
}

// Tracked files that equal HEAD (relative to the project root), or nullopt
// when git or a repository is missing.
std::optional<std::set<std::string>> gitUnmodified(const fs::path& root) {
    const auto git = platform::findOnPath("git");
    if (!git) return std::nullopt;
    auto list = [&](std::vector<std::string> args) -> std::optional<std::set<std::string>> {
        platform::ProcessSpec spec;
        spec.exe = *git;
        spec.args = {"-C", platform::toUtf8(root)};
        spec.args.insert(spec.args.end(), args.begin(), args.end());
        spec.captureOutput = true;
        spec.timeout = std::chrono::milliseconds(10'000);
        auto r = platform::runProcess(spec);
        if (!r || r->exitCode != 0) return std::nullopt;
        std::set<std::string> out;
        const std::string base = fp::normalizePath(platform::toUtf8(root));
        std::string_view v = r->output;
        while (!v.empty()) {
            const auto z = v.find('\0');
            if (auto name = v.substr(0, z); !name.empty()) out.insert(fp::joinPath(base, name));
            if (z == std::string_view::npos) break;
            v.remove_prefix(z + 1);
        }
        return out;
    };
    auto tracked = list({"ls-files", "-z"});
    auto modified = list({"diff", "--name-only", "-z", "--relative", "HEAD"});
    if (!tracked || !modified) return std::nullopt;
    for (const auto& m : *modified) tracked->erase(m);
    return tracked;
}

void writeIsolated(const fs::path& file, const std::set<std::string>& set) {
    std::string text;
    for (const auto& f : set) text += f + "\n";
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (set.empty() && !platform::statFile(file).exists) return;
    (void)platform::writeIfChanged(file, text);
}

}  // namespace

std::optional<Prepared> prepare(Session& s, const std::string& config, bool replan) {
    const auto t0 = std::chrono::steady_clock::now();
    platform::stopBackground(platform::fromUtf8(exec::backgroundLock(platform::toUtf8(s.root / "out" / config))));
    Prepared p;
    const auto req = discoveryRequest(s, model::configPlatform(config));
    if (req.platform.empty()) offerTunedClang(req.prefer);
    auto tc = toolchain::discover(req);
    if (!tc) {
        s.report(tc.error());
        return std::nullopt;
    }
    p.toolchain = std::move(*tc);
    diag::verbose("toolchain: {}", p.toolchain->describe());

    // ---- --time-trace (Clang -ftime-trace), sticky per config
    const fs::path traceStamp = stateDir(s) / config / "time-trace";
    bool timeTrace = s.timeTrace.value_or(platform::statFile(traceStamp).exists);
    if (timeTrace && p.toolchain->family() != toolchain::Family::Clang &&
        p.toolchain->family() != toolchain::Family::ClangCl) {
        if (s.timeTrace) diag::warn("--time-trace needs Clang or clang-cl ({} has no per-header trace); ignored",
                                    toolchain::toString(p.toolchain->family()));
        timeTrace = false;
    }
    if (s.timeTrace) {
        std::error_code ec;
        if (timeTrace) {
            fs::create_directories(traceStamp.parent_path(), ec);
            (void)platform::writeIfChanged(traceStamp, "on\n");
        } else {
            fs::remove(traceStamp, ec);
        }
    }

    if (auto cfg = model::resolveConfig(*s.manifest, config); !cfg) {
        s.report(cfg.error());
        return std::nullopt;
    }

    // ---- packages (Doc 9 §9.4): cheap when nothing changed (stamp + probe cache)
    auto packages = resolveDependencies(s, *p.toolchain, false);
    if (!packages) return std::nullopt;

    const fs::path cfgState = stateDir(s) / config;
    const fs::path graphBin = cfgState / "graph.bin";
    const fs::path globFile = cfgState / "globdirs.txt";

    const fs::path isolatedFile = s.root / "out" / config / "unity-isolated.txt";
    std::set<std::string> isolated = readIsolated(isolatedFile);
    const std::set<std::string> unsafe = readIsolated(unityUnsafeFile(s, config));
    const auto alone = [&] {
        std::set<std::string> all = isolated;
        all.insert(unsafe.begin(), unsafe.end());
        return all;
    };
    const std::set<std::string> pchUnsafe = readIsolated(pchUnsafeFile(s, config));
    const bool keepStatic = platform::statFile(componentUnsafeFile(s, config)).exists;
    const auto exceptions = [&] {  // for the key
        std::set<std::string> all = alone();
        if (keepStatic) all.insert("static");
        for (const auto& f : pchUnsafe) all.insert("pch " + f);
        for (const auto& file : {sharedFunctionsFile(s, config), keptFunctionsFile(s, config)})
            if (const auto text = platform::readFile(file)) all.insert("shared functions " + fp::hashBytes(*text).hex());
        if (s.recordProfile) all.insert("record a profile");
        else if (const auto st = platform::statFile(profileFile(s, config)); st.exists) all.insert(std::format("profile {} {}", st.mtimeNs, st.size));
        return all;
    };

    // ---- the no-op fast path
    std::optional<graph::Graph> previous;
    if (auto bytes = platform::readFile(graphBin)) {
        fp::Hash256 storedKey;
        if (auto g = graph::Graph::deserialize(*bytes, storedKey)) {
            std::vector<std::string> dirs;
            for (const auto& d : readGlobDirs(globFile)) dirs.push_back(d.path);
            bool newlyEdited = false;
            if (hasUnity(*g)) {
                for (auto& f : editedUnityMembers(*g)) newlyEdited |= isolated.insert(f).second;
                if (newlyEdited) diag::verbose("unity: isolating files edited since the last build");
            }
            const auto key = inputsKey(s, config, *p.toolchain, dirs, packages->key, g->meta().compilerLauncher, exceptions(), timeTrace);
            if (!replan && !newlyEdited && key == storedKey && exec::responseFilesPresent(*g) &&
                platform::statFile(platform::fromUtf8(g->meta().buildDir) / "build.ninja").exists) {
                diag::debug("graph.bin is current; skipping resolve and plan ({} us)",
                            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                p.graph = std::move(*g);
                return p;
            }
            previous = std::move(*g);
        } else {
            diag::debug("{}", g.error().message);
        }
    }

    // ---- plan
    diag::Diagnostics diags;
    auto pm = model::buildModel(*s.manifest, *p.toolchain, config, diags, &*packages, keepStatic);
    s.report(diags);
    if (!pm) return std::nullopt;
    if (pm->config.unity) {
        std::set<std::string> edited;
        if (previous && hasUnity(*previous)) edited = editedUnityMembers(*previous);
        // Tracked files back at their committed state rejoin their chunk;
        // files just edited and files git does not track stay out.
        if (!isolated.empty())
            if (auto clean = gitUnmodified(s.root))
                std::erase_if(isolated, [&](const std::string& f) { return clean->contains(f) && !edited.contains(f); });
        isolated.insert(edited.begin(), edited.end());
        pm->unityIsolated = alone();
    } else {
        isolated.clear();
    }
    writeIsolated(isolatedFile, isolated);
    if (timeTrace) {
        // Traced compiles write a .json the caches do not know about, and the
        // timings should be real compiles: no caching in a traced build.
        for (auto& t : pm->targets) t.compile.timeTrace = true;
        if (pm->ownCache || !pm->compilerLauncher.empty()) diag::info("time trace: compiles are not cached while it is on");
        pm->ownCache = false;
        pm->compilerLauncher.clear();
        pm->launcherEnv.clear();
    }
    if (std::ranges::any_of(pm->targets, &model::Target::projectPch)) {
        const auto t1 = std::chrono::steady_clock::now();
        auto state = readProjectPchs(s, config);
        const auto cacheDir = platform::userCacheDir();
        model::chooseProjectPchs(*pm, *p.toolchain, pchUnsafe, state, cacheDir ? *cacheDir / "scans" : fs::path());
        std::error_code ec;
        fs::create_directories(projectPchFile(s, config).parent_path(), ec);
        if (auto w = platform::writeIfChanged(projectPchFile(s, config), state.serialize()); !w) s.report(w.error());
        diag::debug("project PCHs: {} of {} files read, in {} ms", pm->projectPchs.size(), state.files.size(),
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count());
    }
    if (!applyProfile(s, config, *p.toolchain, *pm)) return std::nullopt;
    if (auto shared = readSharedFunctions(s, config); !shared.owned.empty()) {
        if (p.toolchain->supportsSharedFunctions()) pm->sharedFunctions = std::move(shared);
        else diag::verbose("{} is not used: this compiler cannot leave functions out", platform::toUtf8(sharedFunctionsFile(s, config).filename()));
    }
    auto g = graph::plan(*pm, *p.toolchain);
    if (!g) {
        s.report(g.error());
        return std::nullopt;
    }

    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return std::nullopt;
    }
    exec::Tools tools{*ninja, ""};
    // build.ninja runs this very binary for its wrappers, whatever it is named.
    if (auto self = platform::executablePath()) tools.self = platform::toUtf8(*self);

    // A different compiler or environment invalidates every output, but Ninja
    // only sees command lines. Remove the old outputs so everything rebuilds
    // (see docs/design/adr-004).
    if (previous && previous->meta().toolchainFingerprint != g->meta().toolchainFingerprint) {
        diag::info("toolchain changed; cleaning '{}' before rebuilding", config);
        if (platform::statFile(platform::fromUtf8(previous->meta().buildDir) / "build.ninja").exists)
            (void)exec::runNinjaTool(*previous, tools, "clean");
    }

    auto emitted = exec::writeBuildFiles(*g, tools);
    if (!emitted) {
        s.report(emitted.error());
        return std::nullopt;
    }
    if (auto cc = exporter::writeCompileCommands(*g); !cc) s.report(cc.error());
    // Unity sources and PCH wrappers the new graph no longer writes (Ninja's
    // cleandead only knows build outputs). With another root they may be the new
    // graph's files under another name: the same folder through a symbolic link.
    if (previous && previous->meta().root == g->meta().root) {
        std::set<std::string> now;
        for (const auto& [path, content] : g->meta().files) now.insert(path);
        for (const auto& [path, content] : previous->meta().files)
            if (!now.contains(path)) {
                std::error_code ec;
                fs::remove(platform::fromUtf8(path), ec);
            }
    }
    // Delete outputs that the new graph no longer produces (Doc 16 §16.8).
    if (emitted->changed && fs::exists(platform::fromUtf8(g->meta().buildDir) / ".ninja_log"))
        (void)exec::runNinjaTool(*g, tools, "cleandead");

    // Persist graph.bin last: it is only valid once build.ninja matches it.
    std::vector<std::string> keyDirs = pm->globDirs;
    keyDirs.insert(keyDirs.end(), s.manifest->listedDirs.begin(), s.manifest->listedDirs.end());
    std::string dirs;
    for (const auto& d : keyDirs) dirs += d + "\n";
    if (auto w = platform::atomicWrite(globFile, dirs); !w) s.report(w.error());
    const auto key = inputsKey(s, config, *p.toolchain, keyDirs, packages->key, pm->compilerLauncher, exceptions(), timeTrace);
    if (auto w = platform::atomicWrite(graphBin, g->serialize(key)); !w) s.report(w.error());
    // Keep .windhover and out out of version control without asking the user to.
    (void)platform::writeIfChanged(stateDir(s) / ".gitignore", "*\n");
    (void)platform::writeIfChanged(s.root / "out" / ".gitignore", "*\n");

    diag::debug("planned {} actions in {} ms", g->actions().size(),
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    p.graph = std::move(*g);
    p.regenerated = true;
    return p;
}

// Writes the Chrome trace of the steps this build ran, next to build.ninja
// (Doc 4 §4.B.6), and returns those steps' actions (nullopt when the log
// cannot tell which ran). `writing` is the trace being written meanwhile.
std::optional<std::vector<graph::ActionId>> writeTrace(const graph::Graph& g, const fs::path& ninjaLog, std::uint64_t sizeBefore,
                                                       const std::string& cacheLines, std::future<void>& writing) {
    const auto st = platform::statFile(ninjaLog);
    if (!st.exists || st.size <= sizeBefore) return std::nullopt;
    auto text = platform::readFile(ninjaLog);
    if (!text) return std::nullopt;
    auto steps = profile::stepsOf(g, profile::lastRun(*text, sizeBefore));
    if (steps.empty()) return std::nullopt;
    // The cache status of this build's steps, for the trace and for later
    // `report` and `--flamegraph` runs.
    const fs::path statusFile = platform::fromUtf8(g.meta().buildDir) / "cache-status.txt";
    std::error_code ec;
    if (cacheLines.empty()) fs::remove(statusFile, ec);
    else (void)platform::atomicWriteUnflushed(statusFile, cacheLines);
    profile::applyCacheStatus(g, steps, cacheLines);
    std::vector<graph::ActionId> ran;
    ran.reserve(steps.size());
    for (const auto& s : steps) ran.push_back(s.action);
    const fs::path trace = platform::fromUtf8(g.meta().buildDir) / "trace.json";
    diag::verbose("trace: {}", platform::toUtf8(trace));
    writing = std::async(std::launch::async, [&g, trace, steps = std::move(steps)] {
        if (auto w = platform::atomicWriteUnflushed(trace, profile::chromeTrace(g, steps)); !w) diag::debug("{}", w.error().message);
    });
    return ran;
}

std::map<std::uint32_t, profile::CompileTrace> loadTimeTraces(const graph::Graph& g) {
    std::map<std::uint32_t, profile::CompileTrace> out;
    for (std::uint32_t i = 0; i < g.actions().size(); ++i) {
        const auto file = profile::timeTracePath(g, g.actions()[i]);
        if (file.empty()) continue;
        if (auto text = platform::readFile(platform::fromUtf8(file)))
            if (auto t = profile::parseTimeTrace(*text)) out.emplace(i, std::move(*t));
    }
    return out;
}

void writeFlameGraph(const graph::Graph& g, const std::optional<std::string>& requested) {
    if (!requested) return;
    const fs::path buildDir = platform::fromUtf8(g.meta().buildDir);
    std::string text;
    if (auto t = platform::readFile(buildDir / ".ninja_log")) text = std::move(*t);
    const auto latest = profile::stepsOf(g, profile::latestPerOutput(profile::parseNinjaLog(text)));
    if (latest.empty()) {
        diag::info("flame graph: no step timings yet (build first)");
        return;
    }
    auto last = profile::stepsOf(g, profile::lastRun(text));
    if (auto c = platform::readFile(buildDir / "cache-status.txt")) profile::applyCacheStatus(g, last, *c);
    const fs::path file = requested->empty() ? buildDir / "build.flamegraph" : platform::fromUtf8(*requested);
    std::string ext = platform::toUtf8(file.extension());
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // Other formats: write the .flamegraph next to it, then let Flamegrapher convert.
    const bool convert = ext == ".svg" || ext == ".html" || ext == ".png" || ext == ".json";
    fs::path data = file;
    if (convert) data.replace_extension(".flamegraph");
    const std::string bytes = profile::flameGraphFile(g, latest, last, loadTimeTraces(g));
    if (bytes.empty()) {
        diag::info("flame graph: could not encode the .flamegraph file");
        return;
    }
    if (auto w = platform::atomicWrite(data, bytes); !w) {
        diag::info("flame graph: {}", w.error().message);
        return;
    }
    const auto viewer = findFlamegrapher();
    if (convert) {
        if (!viewer) {
            diag::info("flame graph: {} (install Flamegrapher to convert it to {})", platform::toUtf8(data), ext.substr(1));
            return;
        }
        platform::ProcessSpec spec;
        spec.exe = *viewer;
        spec.args = {"convert", platform::toUtf8(data), ext.substr(1), "-o", platform::toUtf8(file)};
        spec.captureOutput = true;
        auto r = platform::runProcess(spec);
        if (!r || r->exitCode != 0) {
            diag::info("flame graph: {} (flamegrapher convert failed{}{})", platform::toUtf8(data), r ? ": " : "",
                       r ? r->output : std::string());
            return;
        }
        diag::info("flame graph: {} (data: {})", platform::toUtf8(file), platform::toUtf8(data));
        return;
    }
    diag::info("flame graph: {} (open it with: flamegrapher {})", platform::toUtf8(file),
               platform::quoteArg(platform::toUtf8(file)));
}

// One line about Windhover's own cache after a build.
void reportCache(const exec::CacheLogCounts& c) {
    const std::size_t total = c.elsewhere + c.hits + c.stored + c.misses + c.failed + c.mismatches + c.remoteErrors + c.quarantined;
    if (total == 0) return;
    std::string line = std::format("cache: {} hit{}", c.hits, c.hits == 1 ? "" : "s");
    if (c.remoteHits) line += std::format(" ({} remote)", c.remoteHits);
    line += std::format(", {} stored", c.stored);
    if (c.elsewhere) line += std::format(", {} done by other computers", c.elsewhere);
    if (c.sameCode) line += std::format(" ({} only half compiled: their code means the same)", c.sameCode);
    if (c.uploaded) line += std::format(" ({} uploaded)", c.uploaded);
    if (c.remoteErrors) line += std::format(", remote unreachable for {} step{}", c.remoteErrors, c.remoteErrors == 1 ? "" : "s");
    if (c.misses) line += std::format(", {} not cacheable", c.misses);
    if (c.mismatches) line += std::format(", {} VERIFICATION MISMATCH{}", c.mismatches, c.mismatches == 1 ? "" : "ES");
    if (c.quarantined)
        line += std::format(", {} not cached after a verification mismatch (see `wind cache`)", c.quarantined);
    diag::info("{}", line);
}

// At most once an hour, when the build stored something (Doc 7 §7.4).
void trimCache(const exec::CacheLogCounts& c) {
    if (c.stored == 0) return;
    const auto root = cache::defaultRoot();
    if (!root) return;
    const fs::path stamp = *root / "gc.stamp";
    std::error_code ec;
    const auto last = fs::last_write_time(stamp, ec);
    if (!ec && fs::file_time_type::clock::now() - last < std::chrono::hours(1)) return;
    (void)platform::atomicWrite(stamp, "");
    cache::Store store(*root);
    const auto r = store.gc(cache::quotaBytes());
    if (r.entriesRemoved || r.blobsRemoved)
        diag::info("cache: trimmed to {} MiB (removed {} entries, {} blobs)", r.bytesAfter >> 20, r.entriesRemoved,
                   r.blobsRemoved);
}

namespace {

#ifdef _WIN32
constexpr bool kWindowsPaths = true;
#else
constexpr bool kWindowsPaths = false;
#endif

// What a build that starts over without its unsafe unity sources keeps.
struct UnityRetry {
    int round = 0;
    std::int64_t startStamp = 0;
    std::uint64_t logSize = 0;
    bool fromLinks = false;
    std::set<std::string> added;  // sources these rounds took out of their chunks
    std::set<std::string> pchAdded;  // or compile without their project PCH
    bool keptStatic = false;  // link_mode = "auto" went back to static libraries
    bool replanned = false;  // an edit changed what the project PCHs depend on
    int sharedRound = 0;  // rounds that gave objects back a function its owner no longer defines
};

std::vector<std::string> split(const std::string& text, char by) {
    std::vector<std::string> parts;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = std::min(text.find(by, at), text.size());
        if (end > at) parts.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return parts;
}

std::vector<std::string> helperHosts(const BuildOptions& o) {
    return o.with.empty() ? split(platform::getEnv("WINDHOVER_WITH").value_or(""), ' ') : o.with;
}

int buildOutputs(Session& s, Prepared& p, const std::string& config, const BuildOptions& o,
                 std::vector<std::string> outputs, UnityRetry retry) {
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return kUsage;
    }
    exec::Tools tools{*ninja, ""};
    if (auto self = platform::executablePath()) tools.self = platform::toUtf8(*self);
    exec::RunOptions ro;
    ro.jobs = o.jobs;
    ro.keepGoing = o.keepGoing;
    ro.verbose = o.verbose;
    ro.explain = o.explain;
    ro.outputs = std::move(outputs);
    const bool sharing = graph::sharesFunctions(*p.graph);
    ro.unityRetry = hasUnity(*p.graph) || hasProjectPch(*p.graph) || sharing || p.graph->meta().componentAuto;
    if (retry.round == 0 && !retry.replanned && retry.sharedRound == 0) diag::info("building {} ({}) with {}", s.manifest->project.name.value, config, p.toolchain->describe());
    // Inputs that changed behind Ninja's back (older copies, preserved mtimes).
    // Phase timings for `--log=debug` (where Windhover's own time goes around Ninja).
    auto phase = [t = std::chrono::steady_clock::now()](std::string_view what) mutable {
        const auto now = std::chrono::steady_clock::now();
        diag::debug("time: {} {} us", what, std::chrono::duration_cast<std::chrono::microseconds>(now - t).count());
        t = now;
    };
    // Once a changed input shows that there is work, Ninja starts loading its
    // files next to the rest of the checks.
    std::optional<platform::GatedChild> early;
    const auto startEarly = [&] {
        if (!early) early = exec::startNinjaEarly(*p.graph, tools, ro);
    };
    const auto pre = exec::invalidateChangedInputs(*p.graph, startEarly, p.inputs.valid() ? p.inputs.get() : nullptr, true, ro.outputs);
    if (!pre) s.report(pre.error());
    phase("pre-pass");
    if (pre && pre->headerErrors) {
        // As Ninja prints a failed step.
        diag::write(diag::Stream::Out, *pre->headerErrors);
        return kBuildFailed;
    }
    if (pre && !retry.replanned && (projectPchsOutdated(s, config, p, pre->changedFiles) || modulesOutdated(*p.graph, pre->changedFiles))) {
        early.reset();
        auto again = prepare(s, config, true);
        if (!again) return kUsage;
        p = std::move(*again);
        retry.replanned = true;
        return buildOutputs(s, p, config, o, std::move(ro.outputs), std::move(retry));
    }
    const fs::path ninjaLog = platform::fromUtf8(p.graph->meta().buildDir) / ".ninja_log";
    const auto logBefore = platform::statFile(ninjaLog);
    // Doc 19 P4a: nothing changed since a build that made these outputs, so
    // Ninja would only re-stat the same files and say so.
    if (pre && !ro.explain && exec::provenUpToDate(*p.graph, *pre, ro.outputs)) {
        phase("up-to-date check");
        diag::info("no work to do");
        writeFlameGraph(*p.graph, o.flamegraph);
        return kOk;
    }
    std::string lastNote = exec::forgetUpToDate(*p.graph);
    // Look at every output again when some were written behind Ninja's back.
    if (pre && pre->kept) lastNote.clear();
    const auto* used = pre && pre->usedPchs ? &*pre->usedPchs : nullptr;
    if (exec::refreshStalePchs(*p.graph, tools, used)) lastNote.clear();
    phase("precompiled headers");
    exec::syncLauncherServer(*p.graph);
    if (retry.round == 0 && retry.sharedRound == 0) {
        retry.startStamp = exec::buildStartStamp(*p.graph);
        retry.logSize = logBefore.exists ? logBefore.size : 0;
    }
    const std::int64_t startStamp = retry.startStamp;
    std::unique_ptr<exec::Helpers> helpers;
    // Doc 19 P5: take what is cached before Ninja starts.
    if ((p.graph->meta().ownCache || exec::compiledAhead(*p.graph)) && !ro.explain) {
        const auto st = exec::restoreFromCache(*p.graph, tools, {ro.outputs, startStamp, p.regenerated, ro.jobs});
        diag::debug("cache: {} steps looked up, {} hits here, {} on the remote ({:.1f} MiB)", st.candidates, st.local, st.fetched,
                    static_cast<double>(st.bytes) / (1024.0 * 1024.0));
        if (st.wroteLogs) early.reset();  // it read them as they were before
        if (exec::refreshStalePchs(*p.graph, tools, used, st.pchsToMake) || st.filledPchs) lastNote.clear();
        phase("restore");
        // A few compiles are done here before another computer has answered.
        const auto hosts = helperHosts(o);
        if (!hosts.empty() && st.compilesLeft > (ro.jobs ? ro.jobs : platform::hardwareConcurrency())) {
            auto h = exec::Helpers::start(*p.graph, tools, hosts, ro.jobs);
            if (!h) {
                s.report(h.error());
                return kUsage;
            }
            helpers = std::move(*h);
            ro.helpers = helpers->address();
            ro.jobs = helpers->jobs();
            early.reset();
        }
    } else if (p.graph->meta().ownCache) {
        (void)exec::refreshStalePchs(*p.graph, tools, used, exec::fillPlaceholders(*p.graph));
        lastNote.clear();
    }
    auto rc = exec::runNinja(*p.graph, tools, ro, early ? &*early : nullptr);
    phase("ninja");
    if (helpers) {
        for (const auto& line : split(helpers->summary(), '\n')) diag::info("{}", line);
        helpers.reset();  // the graph may go before the next round
        ro.helpers.clear();
        ro.jobs = o.jobs;
    }
    const exec::CacheLogCounts cacheLog = exec::takeCacheLog(*p.graph);  // without [cache] the standard headers' PCHs
    std::future<void> traceWriting;  // waits for the end of the writing when it goes
    const auto ranActions = writeTrace(*p.graph, ninjaLog, retry.logSize, cacheLog.lines, traceWriting);
    phase("trace");
    if (p.graph->meta().ownCache) reportCache(cacheLog);
    trimCache(cacheLog);
    writeFlameGraph(*p.graph, o.flamegraph);
    if (!rc) {
        s.report(rc.error());
        return kInternal;
    }
    if (sharing) {
        // An edit can end an owner's own use of a function that others leave out.
        const fs::path checked = platform::fromUtf8(p.graph->meta().buildDir) / "shared-functions-checked.txt";
        const auto last = platform::readFile(checked);
        const std::int64_t since = last && *rc == 0 ? std::strtoll(last->c_str(), nullptr, 10) : 0;  // after a failure: all objects
        auto shared = readSharedFunctions(s, config);
        const bool again = exec::repairSharedFunctions(*p.graph, shared, since);
        if (auto w = platform::writeIfChanged(keptFunctionsFile(s, config), graph::serializeFunctions(shared.kept)); !w) s.report(w.error());
        phase("shared functions");
        if (again && retry.sharedRound < 10) {
            (void)exec::takeUnityFailures(*p.graph, false);  // links that miss those functions
            diag::verbose("shared functions: compiling again what uses functions that their owner no longer has");
            ++retry.sharedRound;
            auto next = prepare(s, config);
            if (!next) return kUsage;
            if (traceWriting.valid()) traceWriting.get();  // it reads the old graph
            p = std::move(*next);
            return buildOutputs(s, p, config, o, std::move(ro.outputs), std::move(retry));
        }
        (void)platform::atomicWriteUnflushed(checked, std::to_string(startStamp));
    }
    const auto keepStatic = [&] {
        (void)platform::writeIfChanged(componentUnsafeFile(s, config), "static\n");
        retry.keptStatic = true;
        ++retry.round;
        auto again = prepare(s, config);
        if (!again) return static_cast<int>(kUsage);
        if (traceWriting.valid()) traceWriting.get();  // it reads the old graph
        p = std::move(*again);
        const int result = buildOutputs(s, p, config, o, std::move(ro.outputs), std::move(retry));
        if (result == kOk)
            diag::info("link_mode = \"auto\": some programs do not work with shared libraries, so the libraries stay static\n"
                       "      (until `wind clean`; the next build with -v shows why)");
        return result;
    };
    if (*rc == 0 && p.graph->meta().componentAuto) {
        const bool found = exec::programsFindSymbols(*p.graph, ro.outputs);
        phase("symbols");
        if (!found) return keepStatic();
    }
    if (*rc != 0 && ro.unityRetry) {
        // Compile what does not work in a unity chunk on its own. The errors name
        // the culprits; when that did not settle it twice, the whole chunk goes.
        const auto failures = exec::takeUnityFailures(*p.graph, retry.round >= 2);
        if (p.graph->meta().componentAuto && (failures.shared || (failures.links && exec::sharedLinksMayFail(*p.graph)))) {
            diag::verbose("link_mode = \"auto\": linking with shared libraries failed:\n{}", failures.otherErrors);
            return keepStatic();
        }
        if (!failures.otherErrors.empty()) diag::write(diag::Stream::Out, failures.otherErrors);
        if (!failures.pchSources.empty()) {
            auto unsafe = readIsolated(pchUnsafeFile(s, config));
            unsafe.insert(failures.pchSources.begin(), failures.pchSources.end());
            retry.pchAdded.insert(failures.pchSources.begin(), failures.pchSources.end());
            writeIsolated(pchUnsafeFile(s, config), unsafe);
            diag::verbose("project PCH: compiling {} sources without it", failures.pchSources.size());
        }
        if (failures.otherErrors.empty() && failures.sources.empty() && !failures.pchSources.empty()) {
            ++retry.round;
            auto again = prepare(s, config);
            if (!again) return kUsage;
            if (traceWriting.valid()) traceWriting.get();  // it reads the old graph
            p = std::move(*again);
            return buildOutputs(s, p, config, o, std::move(ro.outputs), std::move(retry));
        }
        if (failures.otherErrors.empty() && !failures.sources.empty()) {
            retry.fromLinks |= failures.fromLinks;
            auto unsafe = readIsolated(unityUnsafeFile(s, config));
            std::string names;
            for (const auto& f : failures.sources) {
                unsafe.insert(f);
                retry.added.insert(f);
                names += (names.empty() ? "\"" : ", \"") + fp::relativeTo(f, p.graph->meta().root, kWindowsPaths) + "\"";
            }
            writeIsolated(unityUnsafeFile(s, config), unsafe);
            diag::info("unity: compiling on their own, because they clash with other sources of their chunk: {}\n"
                       "      (a new checkout skips this step if they are in unity_exclude)", names);
            ++retry.round;
            auto again = prepare(s, config);
            if (!again) return kUsage;
            if (traceWriting.valid()) traceWriting.get();  // it reads the old graph
            p = std::move(*again);
            return buildOutputs(s, p, config, o, std::move(ro.outputs), std::move(retry));
        }
    }
    if (*rc != 0 && !retry.added.empty()) {
        // Sources that do not compile on their own either were not the chunk's fault.
        auto unsafe = readIsolated(unityUnsafeFile(s, config));
        for (const auto& a : p.graph->actions()) {
            if (a.kind != graph::ActionKind::Compile || a.unity || a.inputs.empty() || a.outputs.empty()) continue;
            const auto& source = p.graph->artifact(a.inputs.front()).path;
            if (retry.added.contains(source) && (retry.fromLinks || !platform::statFile(platform::fromUtf8(p.graph->artifact(a.outputs.front()).path)).exists))
                unsafe.erase(source);
        }
        writeIsolated(unityUnsafeFile(s, config), unsafe);
    }
    if (*rc != 0 && !retry.pchAdded.empty()) {
        // The same for sources that do not compile without the project PCH either.
        auto unsafe = readIsolated(pchUnsafeFile(s, config));
        for (const auto& a : p.graph->actions())
            if (a.kind == graph::ActionKind::Compile && !a.inputs.empty() && !a.outputs.empty())
                if (const auto& source = p.graph->artifact(a.inputs.front()).path;
                    retry.pchAdded.contains(source) && !platform::statFile(platform::fromUtf8(p.graph->artifact(a.outputs.front()).path)).exists)
                    unsafe.erase(source);
        writeIsolated(pchUnsafeFile(s, config), unsafe);
    }
    if (*rc != 0 && retry.keptStatic) {
        // The shared libraries were not the reason.
        std::error_code ec;
        fs::remove(componentUnsafeFile(s, config), ec);
    }
    if (*rc != 0) {
        for (const auto& v : exec::variablesUsedAcrossLibraries(*p.graph)) {
            diag::Error e = diag::makeError("E4103", std::format("'{}' uses the variable {} of library '{}', which is a DLL in this "
                                                                 "configuration", v.user, v.symbol, v.owner));
            e.notes.push_back("link_mode = \"component\" shares functions between DLLs, not variables");
            e.help.push_back("put the variable behind a function that returns a reference to it; for a constant, define it in "
                             "the header with `inline`");
            s.report(e);
        }
        return kBuildFailed;
    }
    // Written at the end, once everything else is known to be right.
    auto note = std::async(std::launch::async, [&] {
        return exec::upToDateNote(*p.graph, ro.outputs, lastNote, ranActions ? &*ranActions : nullptr);
    });
    // Nothing ran (the log did not grow): the recorded signatures still hold,
    // unless an input changed without anything to redo (a touch): then they
    // are refreshed so later no-op builds take the fast path again. The same
    // when there were none (deleted, damaged or written by an older version).
    const auto logAfter = platform::statFile(ninjaLog);
    const bool ranSteps = !logBefore.exists || !logAfter.exists || logAfter.size != logBefore.size;
    if (!ranSteps && pre && (!pre->haveSignatures || (pre->changed > 0 && pre->invalidated == 0))) {
        if (auto rec = exec::recordInputSignatures(*p.graph, startStamp); !rec) s.report(rec.error());
    }
    if (ranSteps) {
        const auto rec = exec::recordInputSignatures(*p.graph, startStamp, ranActions ? &*ranActions : nullptr);
        if (!rec) s.report(rec.error());
        phase("signatures");
        // E2101 (Doc 5 §5.4): a compile read a build-folder file it does not wait for.
        const auto bad = exec::undeclaredGeneratedInputs(*p.graph, rec && *rec ? &*ranActions : nullptr);
        phase("E2101 check");
        const std::string& root = p.graph->meta().root;
        for (const auto& u : bad) {
            const std::string in = fp::relativeTo(u.input, root, kWindowsPaths);
            const std::string out = fp::relativeTo(u.output, root, kWindowsPaths);
            diag::Error e = diag::makeError("E2101", std::format("undeclared generated input: {} read {}", out, in));
            if (u.declared) {
                e.notes.push_back("a step produces it, but this compile is not ordered after that step, so a clean "
                                  "or parallel build can read it before it exists or while it is written");
                e.help.push_back("make the target depend on the target that generates it, or set public_headers = true on that [[generate]] step");
            } else {
                e.notes.push_back("no step declares it as an output: a generator wrote it as a side effect, or it was copied there by hand");
                e.help.push_back("list it in the outputs of the [[generate]] step that writes it");
            }
            s.report(e);
            // Rebuilt next time, so the error stays until it is fixed.
            std::error_code ec;
            fs::remove(platform::fromUtf8(u.output), ec);
        }
        if (!bad.empty()) return kBuildFailed;
    }
    if (auto w = exec::recordUpToDate(*p.graph, note.get()); !w) diag::debug("{}", w.error().message);
    phase("up-to-date note");
    return kOk;
}

}  // namespace

int buildOutputs(Session& s, Prepared& p, const std::string& config, const BuildOptions& o,
                 std::vector<std::string> outputs) {
    return buildOutputs(s, p, config, o, std::move(outputs), UnityRetry{});
}

int cmdFetch(Session& s, std::optional<std::string> config) {
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    if (!p->graph->meta().ownCache || p->graph->meta().cacheRemote.empty()) {
        diag::info("nothing to fetch: no [cache] remote with backend = \"windhover\"");
        return kOk;
    }
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return kUsage;
    }
    exec::Tools tools{*ninja, ""};
    if (auto self = platform::executablePath()) tools.self = platform::toUtf8(*self);
    const auto st = exec::restoreFromCache(*p->graph, tools, {.outputs = {}, .startStamp = 0,
                                                                  .commandsChanged = true, .jobs = 0, .fetchOnly = true});
    diag::info("cache: {} out-of-date step{}: {} already cached here, {} fetched ({:.1f} MiB){}", st.candidates,
               st.candidates == 1 ? "" : "s", st.local, st.fetched, static_cast<double>(st.bytes) / (1024.0 * 1024.0),
               st.remoteFailed ? "; the remote failed (see --log=debug)" : "");
    return st.remoteFailed ? kBuildFailed : kOk;
}

toolchain::DiscoveryRequest discoveryRequest(const Session& s, std::string_view platform) {
    toolchain::DiscoveryRequest req;
    req.refresh = s.global.refreshToolchain;
    req.platform = platform;
    if (!s.manifest) {  // `doctor` outside a project: what discovery finds is kept in the user's cache folder
        std::error_code ec;
        req.stateDir = platform::userCacheDir().value_or(fs::temp_directory_path(ec)) / "doctor" / ".windhover";
        return req;
    }
    for (const auto& pref : s.manifest->toolchain.prefer) req.prefer.push_back(pref.value);
    if (s.manifest->toolchain.linker) req.linker = s.manifest->toolchain.linker->value;
    req.stateDir = stateDir(s);
    for (const auto& p : s.manifest->platforms) {
        if (p.name.value != platform) continue;
        const auto text = [](const std::optional<manifest::Located<std::string>>& v) { return v ? v->value : std::string(); };
        // "tools/bin/gcc" is a file of the project, "arm-none-eabi-gcc" a program on PATH.
        const auto path = [&](const std::string& v) { return fp::joinPath(platform::toUtf8(s.root), v); };
        const auto program = [&](const std::string& v) { return v.find_first_of("/\\") == std::string::npos ? v : path(v); };
        auto& to = req.settings;
        to.target = text(p.target);
        to.cc = program(text(p.cc));
        to.cxx = program(text(p.cxx));
        if (p.sysroot) to.sysroot = path(p.sysroot->value);
        to.minVersion = text(p.minVersion);
        for (const auto& [from, list] : {std::pair{&p.flags, &to.flags}, std::pair{&p.linkOptions, &to.linkOptions}, std::pair{&p.runner, &to.runner}})
            for (const auto& v : *from) list->push_back(v.value);
    }
    return req;
}

int buildHostTools(Session& s, const std::string& config, const BuildOptions& o) {
    if (model::configPlatform(config).empty()) return kOk;
    std::set<std::string> tools;
    for (const auto& t : s.manifest->targets)
        for (const auto& g : t.generates) tools.insert(g.tool.value);
    std::erase_if(tools, [&](const std::string& name) {
        return std::ranges::none_of(s.manifest->targets, [&](const auto& t) { return t.name.value == name && t.hostTool && t.hostTool->value; });
    });
    if (tools.empty()) return kOk;
    const std::string here(model::configBase(config));
    // A script says something else for this machine.
    Session own;
    const bool script = !s.manifest->scriptOutput.empty();
    if (script) {
        own.global = s.global;
        own.timeTrace = s.timeTrace;
        if (!loadProject(own)) return kUsage;
    }
    Session& host = script ? own : s;
    auto p = prepare(host, here);
    if (!p) return kUsage;
    std::vector<std::string> outputs;
    for (const auto& t : p->graph->targets())
        if (tools.contains(t.name))
            for (auto out : t.outputs) outputs.push_back(p->graph->artifact(out).path);
    BuildOptions quiet = o;
    quiet.flamegraph.reset();
    return buildOutputs(host, *p, here, quiet, std::move(outputs));
}

// The objects of part `shard` of `shards` of what `outputs` (all targets if
// empty) are built from. Every machine cuts the same list: sources that share a
// precompiled header stay together, and large sources count for more.
static std::vector<std::string> shardOf(const graph::Graph& g, const std::vector<std::string>& outputs, unsigned shard, unsigned shards) {
    std::vector<bool> needed(g.actions().size(), outputs.empty());
    std::vector<graph::ActionId> stack;
    const auto need = [&](graph::ArtifactId a) {
        if (const auto id = g.producerOf(a); id.valid() && !needed[id.v]) {
            needed[id.v] = true;
            stack.push_back(id);
        }
    };
    if (!outputs.empty()) {
        const std::set<std::string_view> wanted(outputs.begin(), outputs.end());
        for (std::uint32_t i = 0; i < g.artifacts().size(); ++i)
            if (wanted.contains(g.artifacts()[i].path)) need(graph::ArtifactId{i});
    }
    while (!stack.empty()) {
        const auto& a = g.action(stack.back());
        stack.pop_back();
        for (const auto* list : {&a.inputs, &a.implicitInputs, &a.orderOnly})
            for (auto in : *list) need(in);
    }
    struct Compile {
        std::string pch, object;
        std::uint64_t cost = 0;
        auto operator<=>(const Compile&) const = default;
    };
    std::vector<Compile> compiles;
    for (std::uint32_t i = 0; i < g.actions().size(); ++i) {
        const auto& a = g.actions()[i];
        if (!needed[i] || a.kind != graph::ActionKind::Compile || a.outputs.empty() || a.inputs.empty()) continue;
        Compile c{{}, g.artifact(a.outputs.front()).path, 60'000};  // its headers, about
        c.cost += platform::statFile(platform::fromUtf8(g.artifact(a.inputs.front()).path)).size;
        for (auto in : a.implicitInputs)
            if (const auto p = g.producerOf(in); p.valid() && g.action(p).kind == graph::ActionKind::Pch) c.pch = g.artifact(in).path;
        compiles.push_back(std::move(c));
    }
    std::ranges::sort(compiles);
    std::uint64_t total = 0, before = 0;
    for (const auto& c : compiles) total += c.cost;
    std::vector<std::string> part;
    for (const auto& c : compiles) {
        if ((before + c.cost / 2) * shards / total == shard - 1) part.push_back(c.object);
        before += c.cost;
    }
    return part;
}

fs::path sharedFunctionsFile(const Session& s, std::string config) {
    std::ranges::replace(config, '/', '-');  // "android-arm64/debug"
    return s.root / platform::fromUtf8("shared-functions." + config + ".txt");
}

fs::path profileFile(const Session& s, std::string config) {
    std::ranges::replace(config, '/', '-');
    return s.root / platform::fromUtf8("profile." + config + ".profdata");
}

fs::path keptFunctionsFile(const Session& s, const std::string& config) {
    return s.root / "out" / config / "shared-functions-kept.txt";
}

int cmdBuild(Session& s, const BuildOptions& o) {
    const auto names = model::configNames(*s.manifest);
    const std::string config = o.config.value_or(names.front());
    if (const int rc = buildHostTools(s, config, o); rc != kOk) return rc;
    // The inputs are looked at while the graph loads.
    auto inputs = std::async(std::launch::async, exec::scanInputs, platform::toUtf8(s.root / "out" / config));
    // Not freed: the process ends soon, and taking a large graph apart takes time.
    auto& p = *new std::optional<Prepared>(prepare(s, config));
    if (!p) return kUsage;
    // Planning and installing packages can write files that steps read.
    if (!p->regenerated && !s.packagesInstalled) p->inputs = std::move(inputs);

    std::vector<std::string> outputs;
    const auto selected = o.targets.empty() ? defaultTargets(s) : o.targets;
    if (o.targets.empty() && !selected.empty())
        diag::verbose("building the default targets: {}", [&] {
            std::string l;
            for (const auto& t : selected) l += (l.empty() ? "" : " ") + t;
            return l;
        }());
    for (const auto& name : selected) {
        const auto targets = p->graph->targets();
        auto it = std::ranges::find_if(targets, [&](const graph::TargetInfo& t) { return t.name == name; });
        if (it == targets.end()) {
            std::vector<std::string> all;
            for (const auto& t : targets) all.push_back(t.name);
            diag::Error e = diag::makeError("E0201", std::format("unknown target '{}'", name));
            if (auto d = diag::didYouMean(name, all)) e.help.push_back(std::format("did you mean '{}'?", *d));
            s.report(e);
            return kUsage;
        }
        for (auto out : it->outputs) outputs.push_back(p->graph->artifact(out).path);
    }
    if (o.shards) {
        if (!p->graph->meta().ownCache) {
            s.report(diag::makeError("", "--shard needs a cache that the machines share: set [cache] backend = \"windhover\""));
            return kUsage;
        }
        outputs = shardOf(*p->graph, outputs, o.shard, o.shards);
        diag::info("part {} of {}: {} compile{}", o.shard, o.shards, outputs.size(), outputs.size() == 1 ? "" : "s");
        if (outputs.empty()) return kOk;
    }
    const int rc = buildOutputs(s, *p, config, o, outputs);
    exec::refreshStalePchsLater(*p->graph, outputs);
    return rc;
}

}  // namespace windhover::cli
