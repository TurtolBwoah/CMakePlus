// `cmakeplus explain <path>`: what a file is in the build and why its next
// build would (or would not) do work (Doc 4 §4.C, Doc 12 M3).
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/explain.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/glob.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

std::string key(std::string_view path) {
    std::string k = fp::normalizePath(path);
    if (kWindows) std::ranges::transform(k, k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return k;
}

std::string_view targetName(const graph::Graph& g, std::uint32_t t) {
    for (const auto& info : g.targets())
        if (&info - g.targets().data() == static_cast<std::ptrdiff_t>(t)) return info.name;
    return {};
}

std::string article(std::string_view noun) {
    return std::string(noun.empty() || std::string_view("aeiou").find(noun.front()) == std::string_view::npos ? "a " : "an ") +
           std::string(noun);
}

// The sources pattern of the declaring manifest that matched `abs`, as
// "\"src/*.cpp\" (cmakeplus.toml:6)", or empty.
std::string matchingPattern(const Session& s, std::string_view target, const std::string& abs) {
    for (const auto& t : s.manifest->targets) {
        if (t.name.value != target) continue;
        const std::string dir = fp::normalizePath(platform::toUtf8(t.origin ? t.origin->dir : s.manifest->dir));
        const std::string rel = fp::relativeTo(abs, dir, kWindows);
        auto try_ = [&](const manifest::StringList& list) -> std::string {
            for (const auto& p : list)
                if (model::globMatch(p.value, rel, kWindows))
                    return std::format("\"{}\" ({}:{})", p.value, p.loc.file, p.loc.line);
            return {};
        };
        if (auto m = try_(t.sources); !m.empty()) return m;
        for (const auto& w : t.whens)
            if (auto m = try_(w.overlay.sources); !m.empty()) return m + std::format(" in [[when]] {}", w.cfgText.value);
    }
    return {};
}

void printStatus(const Session& s, const graph::Graph& g, const exec::Tools& tools, const std::vector<std::string>& outs) {
    auto dr = exec::dryRun(g, tools, outs);
    if (!dr) {
        s.report(dr.error());
        return;
    }
    if (dr->steps.empty()) {
        diag::write(diag::Stream::Out, "  status:  up to date (building it now would do nothing)\n");
        return;
    }
    diag::write(diag::Stream::Out,
                std::format("  status:  out of date; building it runs {} step{}\n", dr->steps.size(), dr->steps.size() == 1 ? "" : "s"));
    if (!dr->reasons.empty()) diag::write(diag::Stream::Out, "  because:\n");
    for (const auto& r : dr->reasons)
        diag::write(diag::Stream::Out, r.path.empty() ? std::format("    {}\n", r.because) : std::format("    {} {}\n", r.path, r.because));
    diag::write(diag::Stream::Out, "  would run:\n");
    for (const auto& st : dr->steps) diag::write(diag::Stream::Out, std::format("    {}\n", st));
}

}  // namespace

int cmdExplain(Session& s, std::optional<std::string> config, const std::vector<std::string>& args) {
    if (args.size() != 1) {
        diag::write(diag::Stream::Err, "usage: cmakeplus explain <file or target> [-c <config>]\n");
        return kUsage;
    }
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    const graph::Graph& g = *p->graph;
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return kUsage;
    }
    const exec::Tools tools{*ninja, ""};
    const std::string root = g.meta().root;
    auto relRoot = [&](std::string_view abs) { return fp::relativeTo(abs, root, kWindows); };

    // A target name means its primary output.
    std::string query = args.front();
    std::string abs;
    for (const auto& t : g.targets())
        if (t.name == query && t.primaryOutput.valid()) abs = g.artifact(t.primaryOutput).path;
    if (abs.empty()) {
        std::error_code ec;
        const fs::path base = s.global.directory.empty() ? fs::current_path(ec) : fs::absolute(s.global.directory, ec);
        abs = fp::joinPath(fp::normalizePath(platform::toUtf8(base)), query);
        // Also accept paths relative to the project root from anywhere inside it.
        bool found = false;
        for (const auto& a : g.artifacts()) found = found || key(a.path) == key(abs);
        if (!found) abs = fp::joinPath(root, query);
    }

    std::map<std::string, graph::ArtifactId> byPath;
    for (std::uint32_t i = 0; i < g.artifacts().size(); ++i) byPath.emplace(key(g.artifacts()[i].path), graph::ArtifactId{i});
    const auto it = byPath.find(key(abs));
    auto out = [](std::string text) { diag::write(diag::Stream::Out, text); };

    if (it != byPath.end()) {
        const graph::ArtifactId id = it->second;
        const auto& art = g.artifact(id);
        out(std::format("{}\n", relRoot(art.path)));
        if (art.producer.valid()) {
            const auto& act = g.action(art.producer);
            const auto tn = targetName(g, act.target);
            out(std::format("  what:    {} file{}, made by \"{}\"\n", article(graph::toString(art.kind)),
                            tn.empty() ? std::string() : std::format(" of target {}", tn), act.description));
            std::size_t headers = 0;
            if (act.hasDeps) {
                if (auto deps = exec::recordedDeps(g, tools, {art.path}); deps && !deps->empty()) {
                    const auto& d = deps->front();
                    std::set<std::string> declared;
                    for (auto in : act.inputs) declared.insert(key(g.artifact(in).path));
                    for (const auto& in : d.inputs) headers += declared.contains(key(fp::joinPath(root, in))) ? 0 : 1;
                    if (!d.valid) out("  note:    the recorded header list is stale (the output changed after it was recorded)\n");
                } else {
                    out("  note:    no header list recorded yet (not built since the last clean)\n");
                }
            }
            std::string ins;
            for (auto in : act.inputs) ins += (ins.empty() ? "" : ", ") + relRoot(g.artifact(in).path);
            if (!ins.empty())
                out(std::format("  inputs:  {}{}\n", ins,
                                headers ? std::format(" + {} header{} from the last build", headers, headers == 1 ? "" : "s") : ""));
        } else {
            std::set<std::string> targets;
            for (auto c : g.consumersOf(id))
                if (auto tn = targetName(g, g.action(c).target); !tn.empty()) targets.emplace(tn);
            out(std::format("  what:    a source file{}\n", targets.empty() ? "" : std::format(" of target {}", *targets.begin())));
            for (const auto& tn : targets)
                if (auto m = matchingPattern(s, tn, art.path); !m.empty())
                    out(std::format("  listed:  target {} sources pattern {}\n", tn, m));
        }
        std::vector<std::string> outs;
        if (art.producer.valid()) outs.push_back(art.path);
        for (auto c : g.consumersOf(id)) {
            const auto& act = g.action(c);
            if (!act.outputs.empty()) {
                if (!art.producer.valid()) out(std::format("  used by: {}\n", act.description));
                if (!art.producer.valid()) outs.push_back(g.artifact(act.outputs.front()).path);
            }
        }
        if (outs.empty()) {
            out("  status:  nothing in the build reads it\n");
            return kOk;
        }
        printStatus(s, g, tools, outs);
        return kOk;
    }

    // Not a node of the graph: maybe a header that compiles recorded.
    auto deps = exec::recordedDeps(g, tools, {});
    if (!deps) {
        s.report(deps.error());
        return kInternal;
    }
    std::vector<std::string> users;
    for (const auto& d : *deps)
        for (const auto& in : d.inputs)
            if (key(fp::joinPath(root, in)) == key(abs)) {
                users.push_back(fp::joinPath(root, d.output));
                break;
            }
    if (users.empty()) {
        auto e = diag::makeError("E0010", std::format("'{}' is not part of the {} build", query, cfg));
        e.help.push_back(platform::statFile(platform::fromUtf8(abs)).exists
                             ? "it is not a source, an output, or a header any compile read in the last build"
                             : "no such file; pass a path relative to the current directory or the project root, or a target name");
        s.report(e);
        return kUsage;
    }
    out(std::format("{}\n  what:    a header read by {} compile{} in the last build\n", relRoot(abs), users.size(),
                    users.size() == 1 ? "" : "s"));
    for (const auto& u : users) {
        std::string desc = relRoot(u);
        if (auto f = byPath.find(key(u)); f != byPath.end() && g.artifact(f->second).producer.valid())
            desc = g.action(g.artifact(f->second).producer).description;
        out(std::format("  used by: {}\n", desc));
    }
    printStatus(s, g, tools, users);
    return kOk;
}

}  // namespace cmakeplus::cli
