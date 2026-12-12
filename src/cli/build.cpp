// The build pipeline: resolve -> plan -> execute (Doc 3 §3.4).
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/export/export.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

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
    return true;
}

bool loadProject(Session& s) {
    if (!findRoot(s)) return false;
    const fs::path& dir = s.root;
    const fs::path file = dir / manifest::kManifestName;
    auto text = platform::readFile(file);
    if (!text) {
        s.report(text.error());
        return false;
    }
    s.manifestText = *text;
    const std::string display(manifest::kManifestName);
    s.sources.add(display, *text);
    diag::Diagnostics diags;
    s.manifest = manifest::parse(*text, display, diags);
    s.report(diags);
    if (!s.manifest) return false;
    s.manifest->dir = dir;
    return true;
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
                      const std::vector<std::string>& globDirs) {
    fp::Hasher h;
    h.field("cmakeplus", versionString());
    h.field("manifest", s.manifestText);
    h.field("config", config);
    h.field("toolchain", tc.fingerprint().hash);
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
            const auto key = inputsKey(s, config, *p.toolchain, dirs);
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
    auto pm = model::buildModel(*s.manifest, *p.toolchain, config, diags);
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
    std::string dirs;
    for (const auto& d : pm->globDirs) dirs += d + "\n";
    if (auto w = platform::atomicWrite(globFile, dirs); !w) s.report(w.error());
    const auto key = inputsKey(s, config, *p.toolchain, pm->globDirs);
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
    ro.outputs = std::move(outputs);
    diag::info("building {} ({}) with {}", s.manifest->project.name.value, config, p.toolchain->describe());
    auto rc = exec::runNinja(*p.graph, tools, ro);
    if (!rc) {
        s.report(rc.error());
        return kInternal;
    }
    return *rc == 0 ? kOk : kBuildFailed;
}

int cmdBuild(Session& s, const BuildOptions& o) {
    const auto names = model::configNames(*s.manifest);
    const std::string config = o.config.value_or(names.front());
    auto p = prepare(s, config);
    if (!p) return kUsage;

    std::vector<std::string> outputs;
    for (const auto& name : o.targets) {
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
