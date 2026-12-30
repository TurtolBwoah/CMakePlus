#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/exec/ahead.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/export/export.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/model/model.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>
#include <windhover/profile/profile.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <iostream>
#include <iterator>
#include <thread>
#include <map>
#include <set>

namespace windhover::cli {

namespace fs = std::filesystem;

int cmdClean(Session& s, std::optional<std::string> config, bool all) {
    std::vector<fs::path> remove;
    if (all) {
        remove = {s.root / "out", s.root / ".windhover"};
    } else {
        std::string cfg;
        if (config) {
            cfg = *config;
        } else {
            // The default config is the first declared one; parse the manifest quietly for it.
            diag::Diagnostics ignored;
            std::vector<manifest::LoadedFile> files;
            auto inputs = scriptInputs(s);
            inputs.quiet = true;
            auto m = manifest::loadWorkspace(s.root, ignored, files, inputs);
            cfg = m ? model::configNames(*m).front() : "debug";
        }
        remove = {s.root / "out" / cfg, s.root / ".windhover" / cfg};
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

int cmdShow(Session& s) {
    if (s.manifest->scriptOutput.empty())
        diag::info("this project has no {} script: {} is all there is", manifest::kScriptName, manifest::kManifestName);
    diag::write(diag::Stream::Out, s.manifest->scriptOutput);
    return kOk;
}

int cmdOptions(Session& s) {
    if (s.manifest->options.empty()) diag::info("this project declares no options");
    std::set<std::string> seen;  // members of a workspace can share one
    for (const auto& o : s.manifest->options) {
        if (!seen.insert(o.name).second) continue;
        std::string line = std::format("{}={}", o.name, o.value);
        if (o.value != o.defaultValue) line += std::format("  (default: {})", o.defaultValue);
        std::string choices;
        for (const auto& c : o.choices) choices += (choices.empty() ? "" : ", ") + c;
        if (!choices.empty()) line += std::format("  [{}]", choices);
        if (!o.help.empty()) line += "\n    " + o.help;
        diag::write(diag::Stream::Out, line + "\n");
    }
    return kOk;
}

int cmdDoctor(Session& s) {
    auto line = [](std::string_view k, std::string_view v) {
        diag::write(diag::Stream::Out, std::format("  {:<22} {}\n", k, v));
    };
    diag::write(diag::Stream::Out, std::format("windhover {}\n\nproject\n", WINDHOVER_VERSION));
    if (s.manifest) {
        line("root", platform::toUtf8(s.root));
        line("name", s.manifest->project.name.value);
        std::string cfgs;
        for (const auto& c : model::configNames(*s.manifest)) cfgs += (cfgs.empty() ? "" : ", ") + c;
        line("configs", cfgs);
    } else {
        line("none here", "`wind new` starts one");
    }

    diag::write(diag::Stream::Out, "\ntoolchain\n");
    auto tc = toolchain::discover(discoveryRequest(s, s.platform));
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
    std::error_code ec;
    const std::string drive = platform::toUtf8((s.manifest ? s.root : fs::current_path(ec)).root_name());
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
        diag::write(diag::Stream::Err, "usage: wind ide vs\n");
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
    std::string self = "wind";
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
    diag::info("open the folder in Visual Studio: Build runs windhover, F5 lists every program and test");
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

namespace {

// What `watch` compares between scans: every file under the project root
// (build folders and dot folders left out), by path, size and mtime.
// shortcut: a full walk per scan (fine up to ~10k files); P10's change
// journals or inotify would make it proportional to the edits.
std::uint64_t treeSignature(const fs::path& root, const fs::path& outDir) {
    fp::Hasher h;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; it != end;
         it.increment(ec)) {
        if (ec) break;
        const auto name = it->path().filename().native();
        if (it->is_directory(ec)) {
            if ((!name.empty() && name[0] == '.') || it->path() == outDir) it.disable_recursion_pending();
            continue;
        }
        const auto st = platform::statFile(it->path());
        h.field("f", platform::toUtf8(it->path()));
        h.field("s", std::to_string(st.size) + ":" + std::to_string(st.mtimeNs));
    }
    const auto d = h.finish();
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | d.bytes[static_cast<std::size_t>(i)];
    return v;
}

}  // namespace

int cmdWatch(Session& s, const BuildOptions& o) {
    auto self = platform::executablePath();
    if (!self) {
        s.report(self.error());
        return kInternal;
    }
    // Background builds give way to the editor and the user's own work.
    platform::lowerPriority();
    // Each round is an ordinary `wind build` (no state of its own).
    platform::ProcessSpec spec;
    spec.exe = *self;
    spec.cwd = s.root;
    spec.args = {"build"};
    if (o.config) spec.args.insert(spec.args.end(), {"-c", *o.config});
    if (o.jobs) spec.args.insert(spec.args.end(), {"-j", std::to_string(o.jobs)});
    if (o.keepGoing) spec.args.push_back("-k");
    spec.args.insert(spec.args.end(), o.targets.begin(), o.targets.end());
    const fs::path outDir = s.root / "out";
    std::uint64_t built = 0;
    for (;;) {
        const auto before = treeSignature(s.root, outDir);
        if (before != built) {
            // Debounce: wait until nothing changed for 200 ms (editors write in steps).
            for (auto last = before;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                const auto now = treeSignature(s.root, outDir);
                if (now == last) break;
                last = now;
            }
            built = treeSignature(s.root, outDir);
            if (auto r = platform::runInteractive(spec); !r) s.report(r.error());
            diag::info("watching for changes (Ctrl+C stops)");
            // A save during the build: its files changed after `built`, so the
            // next scan builds again. shortcut: the running build is not cancelled.
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}

int cmdWarm(Session& s, const BuildOptions& o) {
    const auto& cache = s.manifest->cache;
    if (!cache || !cache->backend || cache->backend->value != manifest::CacheBackend::Windhover ||
        !(cache->portable ? cache->portable->value : cache->remote.has_value())) {
        diag::write(diag::Stream::Err, "error: warm builds in another folder, so it needs a cache that folders share:\n\n"
                                       "[cache]\nbackend = \"windhover\"\nportable = true\n");
        return kUsage;
    }
    if (platform::onBattery()) {
        diag::info("on battery: nothing built");
        return kOk;
    }
    const auto git = platform::findOnPath("git");
    const auto self = platform::executablePath();
    const auto cacheDir = platform::userCacheDir();
    if (!git || !self || !cacheDir) {
        diag::write(diag::Stream::Err, !git ? "error: warm needs git\n" : "error: no folder for the checkout\n");
        return kUsage;
    }
    platform::lowerPriority();
    // A git hook runs with these set, for its own checkout.
    auto env = platform::currentEnvironment();
    static const std::set<std::string> kOfHook{"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_PREFIX", "GIT_COMMON_DIR"};
    std::erase_if(env, [](const platform::EnvVar& v) { return kOfHook.contains(v.first); });
    std::string output;
    auto run = [&](const fs::path& in, std::vector<std::string> args) {
        platform::ProcessSpec spec;
        spec.exe = *git;
        spec.args = {"-C", platform::toUtf8(in), "-c", "core.hooksPath=/dev/null"};
        spec.args.insert(spec.args.end(), args.begin(), args.end());
        spec.env = env;
        spec.captureOutput = true;
        const auto r = platform::runProcess(spec);
        output = r ? trim(r->output) : "git did not start";
        while (output.ends_with('\n')) output.pop_back();
        return r && r->exitCode == 0;
    };
    auto failed = [&](std::string_view what) {
        diag::write(diag::Stream::Err, std::format("error: {} failed:\n{}\n", what, output));
        return kBuildFailed;
    };
    if (!run(s.root, {"rev-parse", "--show-prefix"})) return failed("finding the project's git repository");
    const std::string inRepository = output;
    if (!run(s.root, {"fetch", "--quiet", "origin"})) return failed("git fetch origin");
    const std::string branch = "refs/remotes/origin/" + (o.targets.empty() ? "HEAD" : o.targets.front());
    const std::vector<std::string> resolve{"rev-parse", "--verify", "--quiet", branch + "^{commit}"};
    if (!run(s.root, resolve) && (!o.targets.empty() || !run(s.root, {"remote", "set-head", "origin", "--auto"}) || !run(s.root, resolve)))
        return failed("finding " + branch);
    const std::string commit = output;
    const fs::path tree = *cacheDir / "warm" / fp::Hasher().field("root", platform::toUtf8(s.root)).finish().hexPrefix(16);
    std::error_code ec;
    if (fs::exists(tree / ".git", ec)) {
        if (!run(tree, {"checkout", "--quiet", "--force", "--detach", commit})) return failed("git checkout");
    } else {
        fs::create_directories(tree.parent_path(), ec);
        // --force: the folder was there once and somebody deleted it.
        if (!run(s.root, {"worktree", "add", "--quiet", "--force", "--detach", platform::toUtf8(tree), commit})) return failed("git worktree add");
    }
    if (fs::exists(tree / ".gitmodules", ec) && !run(tree, {"submodule", "--quiet", "update", "--init", "--recursive"}))
        return failed("git submodule update");
    const fs::path project = tree / platform::fromUtf8(inRepository);
    // The project's saved options, as in the checkout that the results are for.
    fs::create_directories(project / ".windhover", ec);
    if (!fs::copy_file(s.root / ".windhover" / "options", project / ".windhover" / "options", fs::copy_options::overwrite_existing, ec))
        fs::remove(project / ".windhover" / "options", ec);
    diag::info("building {} of {} in {}", commit.substr(0, 10), branch, platform::toUtf8(project));
    platform::ProcessSpec spec;
    spec.exe = *self;
    spec.cwd = project;
    spec.env = env;
    spec.args = {"build"};
    if (o.config) spec.args.insert(spec.args.end(), {"-c", *o.config});
    if (o.jobs) spec.args.insert(spec.args.end(), {"-j", std::to_string(o.jobs)});
    if (o.keepGoing) spec.args.push_back("-k");
    // The cache does not store a compile whose sources are newer than 100 ms.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto r = platform::runInteractive(spec);
    if (!r) s.report(r.error());
    return r ? *r : kInternal;
}

int cmdAhead(Session& s, const std::optional<std::string>& config, const std::string& file) {
    platform::binaryStdin();  // the text as it will be saved, line ends included
    const std::string text(std::istreambuf_iterator<char>(std::cin), {});
    if (!findRoot(s)) return kUsage;
    platform::lowerPriority();
    // Only the plan of the last build is read: while someone types, speed counts, and a build
    // takes the object only if its own plan has the same command.
    const std::string source = fp::normalizePath(platform::toUtf8(fs::absolute(platform::fromUtf8(file))));
    fs::path plan;
    std::int64_t newest = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(s.root / ".windhover", ec)) {
        if (config && platform::toUtf8(e.path().filename()) != *config) continue;
        const auto log = platform::statFile(s.root / "out" / e.path().filename() / ".ninja_log");
        const fs::path candidate = e.path() / "graph.bin";
        if (!log.exists || log.mtimeNs <= newest || !platform::statFile(candidate).exists) continue;
        newest = log.mtimeNs;
        plan = candidate;
    }
    fp::Hash256 key;
    const auto g = platform::readFile(plan).and_then([&](const std::string& bytes) { return graph::Graph::deserialize(bytes, key); });
    if (!g) {
        diag::info("nothing was built yet, so there is no command to compile {} with", file);
        return kOk;
    }
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return kUsage;
    }
    exec::Tools tools{*ninja, ""};
    if (auto self = platform::executablePath()) tools.self = platform::toUtf8(*self);
    const auto made = exec::compileAhead(*g, tools, source, text);
    if (!made) {
        s.report(made.error());
        return kInternal;
    }
    diag::info("{} object{} compiled ahead", *made, *made == 1 ? "" : "s");
    return kOk;
}

}  // namespace windhover::cli
