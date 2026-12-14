#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/export/export.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>
#include <cmakeplus/profile/profile.hpp>

#include <format>
#include <map>
#include <set>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

int cmdClean(Session& s, std::optional<std::string> config, bool all) {
    std::vector<fs::path> remove;
    if (all) {
        remove = {s.root / "out", s.root / ".cmakeplus"};
    } else {
        std::string cfg;
        if (config) {
            cfg = *config;
        } else {
            // The default config is the first declared one; parse the manifest quietly for it.
            diag::Diagnostics ignored;
            auto text = platform::readFile(s.root / manifest::kManifestName);
            auto m = text ? manifest::parse(*text, "cmakeplus.toml", ignored) : std::nullopt;
            cfg = m ? model::configNames(*m).front() : "debug";
        }
        remove = {s.root / "out" / cfg, s.root / ".cmakeplus" / cfg};
    }
    for (const auto& p : remove) {
        std::error_code ec;
        const auto n = fs::remove_all(p, ec);
        if (ec) {
            s.report(diag::makeError("", std::format("cannot remove '{}': {}", platform::toUtf8(p), ec.message())));
            return kBuildFailed;
        }
        if (n > 0) diag::info("removed {}", platform::toUtf8(fs::relative(p, s.root)));
    }
    return kOk;
}

namespace {

std::string probe(const std::string& exe, std::vector<std::string> args) {
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(exe);
    spec.args = std::move(args);
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r || r->exitCode != 0) return {};
    std::string out = r->output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return out;
}

}  // namespace

int cmdDoctor(Session& s) {
    auto line = [](std::string_view k, std::string_view v) {
        diag::write(diag::Stream::Out, std::format("  {:<22} {}\n", k, v));
    };
    diag::write(diag::Stream::Out, std::format("cmakeplus {}\n\nproject\n", CMAKEPLUS_VERSION));
    line("root", platform::toUtf8(s.root));
    line("name", s.manifest->project.name.value);
    std::string cfgs;
    for (const auto& c : model::configNames(*s.manifest)) cfgs += (cfgs.empty() ? "" : ", ") + c;
    line("configs", cfgs);

    diag::write(diag::Stream::Out, "\ntoolchain\n");
    toolchain::DiscoveryRequest req;
    for (const auto& p : s.manifest->toolchain.prefer) req.prefer.push_back(p.value);
    if (s.manifest->toolchain.linker) req.linker = s.manifest->toolchain.linker->value;
    req.stateDir = s.root / ".cmakeplus";
    req.refresh = s.global.refreshToolchain;
    auto tc = toolchain::discover(req);
    int rc = kOk;
    if (!tc) {
        s.report(tc.error());
        rc = kUsage;
    } else {
        line("selected", (*tc)->describe());
        for (const auto& [k, v] : (*tc)->details()) line(k, v);
    }

    diag::write(diag::Stream::Out, "\nninja\n");
    if (auto n = exec::findNinja()) {
        line("path", *n);
        line("version", probe(*n, {"--version"}));
    } else {
        line("path", "NOT FOUND");
        rc = kUsage;
    }

#ifdef _WIN32
    diag::write(diag::Stream::Out, "\nsystem\n");
    // Read-only queries: Defender real-time scanning slows builds a lot, and a
    // Dev Drive avoids most of that (Doc 18).
    const std::string ps = "powershell.exe";
    const std::string rtp = probe(ps, {"-NoProfile", "-NonInteractive", "-Command",
                                       "(Get-MpComputerStatus).RealTimeProtectionEnabled"});
    line("defender real-time", rtp.empty() ? "unknown" : rtp);
    const std::string drive = platform::toUtf8(s.root.root_name());
    const std::string devdrv = probe("fsutil.exe", {"devdrv", "query", drive});
    line("dev drive", devdrv.find("trusted") != std::string::npos ? "yes (" + drive + ")"
                      : devdrv.empty()                             ? "unknown"
                                                                   : "no (" + drive + ")");
#endif
    line("cpu threads", std::to_string(platform::hardwareConcurrency()));
    return rc;
}

std::vector<profile::PchSuggestion> pchSuggestions(const graph::Graph& g, const std::vector<profile::Step>& latest) {
    // Direct <...> includes of every C++ source (Doc 18 L6 suggest mode).
    std::map<std::string, std::vector<std::string>> includes;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile || a.inputs.empty()) continue;
        std::vector<graph::ArtifactId> files{a.inputs.front()};
        if (a.unity) files = a.implicitInputs;
        for (auto id : files) {
            const auto& art = g.artifact(id);
            if (art.kind != graph::ArtifactKind::Source || includes.contains(art.path)) continue;
            if (auto text = platform::readFile(platform::fromUtf8(art.path))) includes[art.path] = profile::angleIncludes(*text);
        }
    }
    // Project-owned headers: found in a target's own include folders (-I, /I;
    // system and package folders are -isystem, /external:I).
    std::map<std::uint32_t, std::set<std::string>> projectDirs;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile) continue;
        for (const auto& arg : a.argv)
            for (std::string_view p : {"-I", "/I"})
                if (arg.starts_with(p) && arg.size() > p.size()) projectDirs[a.target].insert(arg.substr(p.size()));
    }
    auto isProject = [&](std::uint32_t t, const std::string& h) {
        for (const auto& d : projectDirs[t])
            if (platform::statFile(platform::fromUtf8(fp::joinPath(d, h))).exists) return true;
        return false;
    };
    return profile::suggestPch(g, includes, latest, isProject, 3, loadTimeTraces(g));
}

int cmdReport(Session& s, std::optional<std::string> config, std::size_t top, bool pch,
              const std::optional<std::string>& flamegraph) {
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    const graph::Graph& g = *p->graph;
    const fs::path buildDir = platform::fromUtf8(g.meta().buildDir);
    std::string text;
    if (auto t = platform::readFile(buildDir / ".ninja_log")) text = std::move(*t);
    auto last = profile::stepsOf(g, profile::lastRun(text));
    if (auto c = platform::readFile(buildDir / "cache-status.txt")) profile::applyCacheStatus(g, last, *c);
    const auto latest = profile::stepsOf(g, profile::latestPerOutput(profile::parseNinjaLog(text)));
    writeFlameGraph(g, flamegraph);
    if (pch) {
        diag::write(diag::Stream::Out, profile::pchReport(pchSuggestions(g, latest), top));
        return kOk;
    }
    profile::ReportOptions o;
    o.top = top;
    diag::write(diag::Stream::Out, profile::report(g, last, latest, o));
    if (const auto traces = loadTimeTraces(g); !traces.empty()) {
        std::uint64_t total = 0;
        for (const auto& [_, t] : traces) total += t.totalUs;
        diag::write(diag::Stream::Out, profile::headerReport(profile::headerCosts(traces), traces.size(), total, g.meta().root, top));
        diag::write(diag::Stream::Out, profile::templateReport(profile::templateCosts(traces, true),
                                                               profile::templateCosts(traces, false), total, top));
    }
    if (platform::statFile(buildDir / "trace.json").exists)
        diag::write(diag::Stream::Out,
                    std::format("\nTrace of the last build: {} (open in https://ui.perfetto.dev or chrome://tracing)\n",
                                fp::relativeTo(fp::normalizePath(platform::toUtf8(buildDir / "trace.json")), g.meta().root, false)));
    return kOk;
}

int cmdIde(Session& s, const std::vector<std::string>& args) {
    if (args.size() != 1 || args.front() != "vs") {
        diag::write(diag::Stream::Err, "usage: cmakeplus ide vs\n");
        return kUsage;
    }
    std::vector<Prepared> prepared;
    for (const auto& cfg : model::configNames(*s.manifest)) {
        auto p = prepare(s, cfg);
        if (!p) return kUsage;
        prepared.push_back(std::move(*p));
    }
    std::vector<const graph::Graph*> graphs;
    for (const auto& p : prepared) graphs.push_back(&*p.graph);
    std::string self = "cmakeplus";
    if (auto exe = platform::executablePath()) self = platform::toUtf8(*exe);
    const auto files = exporter::visualStudioFiles(graphs, self);
    const std::pair<fs::path, const std::string*> outputs[] = {
        {s.root / ".vs" / "tasks.vs.json", &files.tasks},
        {s.root / ".vs" / "launch.vs.json", &files.launch},
        {s.root / "CppProperties.json", &files.cppProperties}};
    for (const auto& [path, text] : outputs) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (auto w = platform::writeIfChanged(path, *text); !w) {
            s.report(w.error());
            return kInternal;
        }
        diag::info("wrote {}", platform::toUtf8(path));
    }
    diag::info("open the folder in Visual Studio: Build runs cmakeplus, F5 lists every program and test");
    return kOk;
}

int cmdGraph(Session& s, std::optional<std::string> config, bool dot) {
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    if (dot) {
        diag::write(diag::Stream::Out, exporter::targetGraphDot(*p->graph));
        return kOk;
    }
    for (auto id : p->graph->topoOrder()) {
        const auto& a = p->graph->action(id);
        diag::write(diag::Stream::Out, std::format("{}  {}\n", a.identity.hexPrefix(12), a.description));
    }
    return kOk;
}

}  // namespace cmakeplus::cli
