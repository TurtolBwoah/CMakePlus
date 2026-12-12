// The build pipeline: resolve -> plan -> execute (Doc 3 §3.4).
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/exec/prepass.hpp>
#include <cmakeplus/export/export.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>
#include <cmakeplus/profile/profile.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

void Session::report(const diag::Error& e) const {
    diag::RenderOptions ro;
    ro.color = global.color;
    diag::write(diag::Stream::Err, diag::render(e, &sources, ro));
}

void Session::report(const diag::Diagnostics& d) const {
    for (const auto& e : d.items()) report(e);
}

bool findRoot(Session& s) {
    std::error_code ec;
    fs::path dir = s.global.directory.empty() ? fs::current_path(ec) : fs::absolute(s.global.directory, ec);
    if (ec) {
        s.report(diag::makeError("", "cannot determine the current directory"));
        return false;
    }
    const fs::path start = dir;
    while (true) {
        if (fs::is_regular_file(dir / manifest::kManifestName, ec)) break;
        if (!s.global.directory.empty() || !dir.has_parent_path() || dir.parent_path() == dir) {
            diag::Error e = diag::makeError(
                "E0006", std::format("no {} found in '{}'{}", manifest::kManifestName, platform::toUtf8(start),
                                     s.global.directory.empty() ? " or any parent directory" : ""));
            e.help.push_back("create one:\n\n    format = 1\n\n    [project]\n    name = \"hello\"\n\n"
                             "    [target.hello]\n    type = \"executable\"\n    sources = [\"src/*.cpp\"]");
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
    return true;
}

bool loadProject(Session& s) {
    if (!findRoot(s)) return false;
    diag::Diagnostics diags;
    std::vector<manifest::LoadedFile> files;
    s.manifest = manifest::loadWorkspace(s.root, diags, files);
    s.manifestText.clear();
    for (const auto& f : files) {
        s.sources.add(f.displayPath, f.text);
        s.manifestText += std::format("{}\n{}\n{}\n", f.displayPath, f.text.size(), f.text);
    }
    s.report(diags);
    return s.manifest.has_value();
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

std::string versionString() { return CMAKEPLUS_VERSION; }

fs::path stateDir(const Session& s) { return s.root / ".cmakeplus"; }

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
                      const std::string& compilerLauncher) {
    fp::Hasher h;
    h.field("cmakeplus", versionString());
    // The binary itself, so a rebuilt cmakeplus (same version string) re-plans.
    if (auto dir = platform::executableDir()) {
#ifdef _WIN32
        const auto st = platform::statFile(*dir / "cmakeplus.exe");
#else
        const auto st = platform::statFile(*dir / "cmakeplus");
#endif
        h.field("self", static_cast<std::uint64_t>(st.exists ? st.mtimeNs : -1));
    }
    h.field("manifest", s.manifestText);
    h.field("config", config);
    h.field("toolchain", tc.fingerprint().hash);
    h.field("packages", packagesKey);
    if (!compilerLauncher.empty()) {
        // A removed or upgraded [cache] launcher re-plans (and reports E0801 if gone).
        const auto st = platform::statFile(platform::fromUtf8(compilerLauncher));
        h.field("launcher", compilerLauncher);
        h.field("mtime", static_cast<std::uint64_t>(st.exists ? st.mtimeNs : -1));
    }
    for (const auto& d : globDirs) {
        const auto st = platform::statFile(platform::fromUtf8(d));
        h.field("dir", d);
        h.field("mtime", static_cast<std::uint64_t>(st.exists ? st.mtimeNs : -1));
    }
    return h.finish();
}

}  // namespace

std::optional<Prepared> prepare(Session& s, const std::string& config) {
    const auto t0 = std::chrono::steady_clock::now();
    Prepared p;
    toolchain::DiscoveryRequest req;
    for (const auto& pref : s.manifest->toolchain.prefer) req.prefer.push_back(pref.value);
    req.stateDir = stateDir(s);
    req.refresh = s.global.refreshToolchain;
    auto tc = toolchain::discover(req);
    if (!tc) {
        s.report(tc.error());
        return std::nullopt;
    }
    p.toolchain = std::move(*tc);
    diag::verbose("toolchain: {}", p.toolchain->describe());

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

    // ---- the no-op fast path
    std::optional<graph::Graph> previous;
    if (auto bytes = platform::readFile(graphBin)) {
        fp::Hash256 storedKey;
        if (auto g = graph::Graph::deserialize(*bytes, storedKey)) {
            std::vector<std::string> dirs;
            for (const auto& d : readGlobDirs(globFile)) dirs.push_back(d.path);
            const auto key = inputsKey(s, config, *p.toolchain, dirs, packages->key, g->meta().compilerLauncher);
            if (key == storedKey && exec::responseFilesPresent(*g) &&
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
    auto pm = model::buildModel(*s.manifest, *p.toolchain, config, diags, &*packages);
    s.report(diags);
    if (!pm) return std::nullopt;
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
    auto self = platform::executableDir();
    exec::Tools tools{*ninja, ""};
#ifdef _WIN32
    tools.self = platform::toUtf8(*self / "cmakeplus.exe");
#else
    tools.self = platform::toUtf8(*self / "cmakeplus");
#endif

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
    // Delete outputs that the new graph no longer produces (Doc 16 §16.8).
    if (emitted->changed && fs::exists(platform::fromUtf8(g->meta().buildDir) / ".ninja_log"))
        (void)exec::runNinjaTool(*g, tools, "cleandead");

    // Persist graph.bin last: it is only valid once build.ninja matches it.
    std::vector<std::string> keyDirs = pm->globDirs;
    keyDirs.insert(keyDirs.end(), s.manifest->listedDirs.begin(), s.manifest->listedDirs.end());
    std::string dirs;
    for (const auto& d : keyDirs) dirs += d + "\n";
    if (auto w = platform::atomicWrite(globFile, dirs); !w) s.report(w.error());
    const auto key = inputsKey(s, config, *p.toolchain, keyDirs, packages->key, pm->compilerLauncher);
    if (auto w = platform::atomicWrite(graphBin, g->serialize(key)); !w) s.report(w.error());
    // Keep .cmakeplus and out out of version control without asking the user to.
    (void)platform::writeIfChanged(stateDir(s) / ".gitignore", "*\n");
    (void)platform::writeIfChanged(s.root / "out" / ".gitignore", "*\n");

    diag::debug("planned {} actions in {} ms", g->actions().size(),
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    p.graph = std::move(*g);
    p.regenerated = true;
    return p;
}

void writeTrace(const graph::Graph& g, const fs::path& ninjaLog, std::uint64_t sizeBefore) {
    // Doc 4 §4.B.6: a Chrome trace of the steps this build ran, next to build.ninja.
    const auto st = platform::statFile(ninjaLog);
    if (!st.exists || st.size <= sizeBefore) return;  // nothing ran
    auto text = platform::readFile(ninjaLog);
    if (!text) return;
    const auto steps = profile::stepsOf(g, profile::lastRun(*text, sizeBefore));
    if (steps.empty()) return;
    const fs::path trace = platform::fromUtf8(g.meta().buildDir) / "trace.json";
    if (auto w = platform::atomicWrite(trace, profile::chromeTrace(g, steps)); !w) diag::debug("{}", w.error().message);
    else diag::verbose("trace: {}", platform::toUtf8(trace));
}

int buildOutputs(Session& s, Prepared& p, const std::string& config, const BuildOptions& o,
                 std::vector<std::string> outputs) {
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return kUsage;
    }
    exec::Tools tools{*ninja, ""};
    exec::RunOptions ro;
    ro.jobs = o.jobs;
    ro.keepGoing = o.keepGoing;
    ro.verbose = o.verbose;
    ro.explain = o.explain;
    ro.outputs = std::move(outputs);
    diag::info("building {} ({}) with {}", s.manifest->project.name.value, config, p.toolchain->describe());
    // Inputs that changed behind Ninja's back (older copies, preserved mtimes).
    if (auto pre = exec::invalidateChangedInputs(*p.graph); !pre) s.report(pre.error());
    const fs::path ninjaLog = platform::fromUtf8(p.graph->meta().buildDir) / ".ninja_log";
    const auto logBefore = platform::statFile(ninjaLog);
    auto rc = exec::runNinja(*p.graph, tools, ro);
    writeTrace(*p.graph, ninjaLog, logBefore.exists ? logBefore.size : 0);
    if (!rc) {
        s.report(rc.error());
        return kInternal;
    }
    if (*rc != 0) return kBuildFailed;
    if (auto rec = exec::recordInputSignatures(*p.graph); !rec) s.report(rec.error());
    return kOk;
}

int cmdBuild(Session& s, const BuildOptions& o) {
    const auto names = model::configNames(*s.manifest);
    const std::string config = o.config.value_or(names.front());
    auto p = prepare(s, config);
    if (!p) return kUsage;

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
    return buildOutputs(s, *p, config, o, std::move(outputs));
}

}  // namespace cmakeplus::cli
