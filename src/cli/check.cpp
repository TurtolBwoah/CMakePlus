// `cmakeplus check --unity` (Doc 18 §18.6): is the code unity-safe? Builds
// every unity chunk, and every chunk member on its own, in throwaway build
// folders (out/check-unity, out/check-single), and reports what fails.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/explain.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/model/std_headers.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace cmakeplus::cli {

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

struct Variant {
    std::optional<graph::Graph> graph;
    exec::CapturedRun run;
};

// The first lines of a compiler's output, indented.
std::string excerpt(const std::string& text, std::size_t maxLines) {
    std::string o;
    std::size_t n = 0, pos = 0;
    while (pos < text.size() && n < maxLines) {
        const auto nl = text.find('\n', pos);
        o += "      " + text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos) + "\n";
        ++n;
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return o;
}

}  // namespace

int cmdCheckUnity(Session& s, std::optional<std::string> config, unsigned jobs) {
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    toolchain::DiscoveryRequest req;
    for (const auto& pref : s.manifest->toolchain.prefer) req.prefer.push_back(pref.value);
    if (s.manifest->toolchain.linker) req.linker = s.manifest->toolchain.linker->value;
    req.stateDir = s.root / ".cmakeplus";
    req.refresh = s.global.refreshToolchain;
    auto tc = toolchain::discover(req);
    if (!tc) {
        s.report(tc.error());
        return kUsage;
    }
    auto packages = resolveDependencies(s, **tc, false);
    if (!packages) return kUsage;
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return kUsage;
    }
    exec::Tools tools{*ninja, ""};
    if (auto self = platform::executablePath()) tools.self = platform::toUtf8(*self);

    std::string batch;
    std::set<std::string> members;
    auto variant = [&](bool unity, const std::string& name) -> std::optional<Variant> {
        diag::Diagnostics diags;
        auto pm = model::buildModel(*s.manifest, **tc, cfg, diags, &*packages);
        s.report(diags);
        if (!pm) return std::nullopt;
        pm->config.name = name;  // the build folder: out/<name>
        pm->config.unity = unity;
        pm->unityIsolated.clear();
        batch = pm->config.unityBatch ? std::to_string(*pm->config.unityBatch) : "by project size";
        auto g = graph::plan(*pm, **tc);
        if (!g) {
            s.report(g.error());
            return std::nullopt;
        }
        if (auto w = exec::writeBuildFiles(*g, tools); !w) {
            s.report(w.error());
            return std::nullopt;
        }
        std::vector<std::string> outs;
        for (const auto& a : g->actions()) {
            if (a.kind != graph::ActionKind::Compile || a.outputs.empty()) continue;
            if (unity && a.unity) {
                outs.push_back(g->artifact(a.outputs.front()).path);
                for (auto id : a.implicitInputs)
                    if (g->artifact(id).kind == graph::ArtifactKind::Source) members.insert(g->artifact(id).path);
            } else if (!unity && !a.inputs.empty() && members.contains(g->artifact(a.inputs.front()).path)) {
                outs.push_back(g->artifact(a.outputs.front()).path);
            }
        }
        Variant v;
        if (!outs.empty()) {
            diag::info("check --unity: compiling {} {} ({})", outs.size(), unity ? "unity chunks" : "chunk members on their own", name);
            auto r = exec::runNinjaCaptured(*g, tools, outs, jobs);
            if (!r) {
                s.report(r.error());
                return std::nullopt;
            }
            v.run = std::move(*r);
        }
        v.graph = std::move(*g);
        return v;
    };

    auto u = variant(true, "check-unity");
    if (!u) return kUsage;
    if (members.empty()) {
        diag::write(diag::Stream::Out, std::format("check --unity ({}): no target has two or more C++ files to combine; nothing to check\n", cfg));
        return kOk;
    }
    auto single = variant(false, "check-single");
    if (!single) return kUsage;

    const std::string root = u->graph->meta().root;
    auto rel = [&](std::string_view p) { return fp::relativeTo(p, root, kWindows); };
    std::map<std::string, const graph::Action*> byOutput;  // relative output -> action
    for (const auto* v : {&*u, &*single})
        for (const auto& a : v->graph->actions())
            for (auto id : a.outputs) byOutput[rel(v->graph->artifact(id).path)] = &a;

    std::size_t chunks = 0;
    for (const auto& a : u->graph->actions()) chunks += a.unity ? 1 : 0;
    std::string o = std::format("check --unity ({}, batch {}): {} unity chunk{} with {} files\n", cfg, batch, chunks,
                                chunks == 1 ? "" : "s", members.size());
    std::set<std::string> exclude;
    std::size_t failures = 0;
    for (const auto* v : {&*u, &*single}) {
        const bool unity = v == &*u;
        const auto failed = exec::parseFailures(v->run.output);
        if (failed.empty() && v->run.exitCode == 0) {
            o += unity ? "  ok    every unity chunk compiles\n" : "  ok    every member compiles on its own\n";
            continue;
        }
        for (const auto& f : failed) {
            ++failures;
            const graph::Action* a = f.outputs.empty() ? nullptr : byOutput[f.outputs.front()];
            if (!a) {
                o += std::format("  FAIL  {}\n{}", f.outputs.empty() ? "?" : f.outputs.front(), excerpt(f.text, 6));
                continue;
            }
            if (unity) {
                std::vector<std::string> mine;
                for (auto id : a->implicitInputs)
                    if (u->graph->artifact(id).kind == graph::ArtifactKind::Source) mine.push_back(u->graph->artifact(id).path);
                o += std::format("  FAIL  {}:\n{}", a->description, excerpt(f.text, 6));
                // Members named in the errors are the likely culprits (a second definition, a leaked macro).
                std::string text = f.text;
                if (kWindows) std::ranges::replace(text, '\\', '/');  // MSVC prints D:\...\src\b.cpp
                for (const auto& m : mine)
                    if (text.find(rel(m)) != std::string::npos || text.find(m) != std::string::npos)
                        if (m != mine.front() || mine.size() == 1) exclude.insert(rel(m));
            } else {
                o += std::format("  FAIL  {} on its own (it relies on something an earlier chunk member includes or defines):\n{}",
                                 a->description, excerpt(f.text, 6));
            }
        }
        if (failed.empty())
            o += std::format("  FAIL  ninja exited with {}:\n{}", v->run.exitCode, excerpt(v->run.output, 6));
    }
    if (!exclude.empty()) {
        std::string list;
        for (const auto& e : exclude) list += (list.empty() ? "\"" : ", \"") + e + "\"";
        o += std::format("\nfiles named in the unity errors: {}\n"
                         "fix them, or compile them on their own with unity_exclude = [{}]\n"
                         "(paths in unity_exclude are relative to the manifest that declares the target)\n",
                         list, list);
    }
    o += failures ? std::format("\ncheck --unity: {} problem{}\n", failures, failures == 1 ? "" : "s")
                  : "\ncheck --unity: the code is unity-safe for this configuration\n";
    diag::write(diag::Stream::Out, o);
    return failures ? kBuildFailed : kOk;
}

}  // namespace cmakeplus::cli

namespace cmakeplus::cli {

// `cmakeplus check --std-pch` (Doc 18 L6): with std_pch the standard headers
// are force-included before the first line of every C++ source, so a
// #define, #undef or #pragma pack that a source puts before one of its
// standard includes would no longer take effect there.
int cmdCheckStdPch(Session& s, std::optional<std::string> config) {
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    toolchain::DiscoveryRequest req;
    for (const auto& pref : s.manifest->toolchain.prefer) req.prefer.push_back(pref.value);
    if (s.manifest->toolchain.linker) req.linker = s.manifest->toolchain.linker->value;
    req.stateDir = s.root / ".cmakeplus";
    req.refresh = s.global.refreshToolchain;
    auto tc = toolchain::discover(req);
    if (!tc) {
        s.report(tc.error());
        return kUsage;
    }
    auto packages = resolveDependencies(s, **tc, false);
    if (!packages) return kUsage;
    diag::Diagnostics diags;
    auto pm = model::buildModel(*s.manifest, **tc, cfg, diags, &*packages);
    s.report(diags);
    if (!pm) return kUsage;

    std::size_t files = 0, problems = 0;
    std::string o;
    for (const auto& t : pm->targets) {
        const bool on = t.pch && t.pch->header.empty();
        std::string block;
        for (const auto& src : t.sources) {
            if (src.language != toolchain::Language::Cxx) continue;
            auto text = platform::readFile(platform::fromUtf8(src.path));
            if (!text) continue;
            ++files;
            for (const auto& h : model::stdPchHazards(*text)) {
                block += std::format("  {}:{}: {}", fp::relativeTo(src.path, s.root.generic_string(), kWindows), h.line, h.text);
                if (!h.header.empty()) block += std::format("  (before <{}>)", h.header);
                block += "\n";
                ++problems;
            }
        }
        if (!block.empty()) o += std::format("{}{}:\n{}", o.empty() ? "" : "\n", t.name + (on ? " (std_pch on)" : ""), block);
    }
    if (problems == 0) {
        diag::write(diag::Stream::Out, std::format("check --std-pch ({}): {} C++ file{} checked; std_pch is safe for all of them\n",
                                                   cfg, files, files == 1 ? "" : "s"));
        return 0;
    }
    o += std::format("\ncheck --std-pch: {} directive{} before a standard include. With std_pch = true the\n"
                     "standard headers are read first, so these would no longer affect them. Move each one\n"
                     "to the compile options (defines = [...]) or after the includes, or keep std_pch off.\n",
                     problems, problems == 1 ? "" : "s");
    diag::write(diag::Stream::Out, o);
    return 1;
}

}  // namespace cmakeplus::cli
