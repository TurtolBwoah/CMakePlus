// `wind templates [<target> [--apply]]` (Doc 19 P9): template
// instantiations that many compiles repeat, and the edit that makes the
// target instantiate them once. Like `pch --apply` it runs only when asked,
// and it edits only when a measurement shows that files compile faster, and
// puts everything back when the project then fails to build.
#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/exec/explain.hpp>
#include <windhover/exec/shared_functions.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/model/model.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <thread>

namespace windhover::cli {

namespace fs = std::filesystem;

void parallel(std::size_t n, const std::function<void(std::size_t)>& fn) {
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;  // not jthread: libc++ 18 lacks it
    for (std::size_t t = 0; t < std::min<std::size_t>(n, std::max(1u, platform::hardwareConcurrency())); ++t)
        pool.emplace_back([&] {
            for (std::size_t i; (i = next++) < n;) fn(i);
        });
    for (auto& t : pool) t.join();
}

platform::ProcessSpec compileLike(const graph::Graph& g, const graph::Action& like, const std::string& output,
                                  const std::string& source, const std::vector<std::string>& extra) {
    std::vector<std::pair<std::string, std::string>> renames;
    for (std::size_t i = 0; i < like.outputs.size(); ++i) renames.emplace_back(g.artifact(like.outputs[i]).path, i == 0 ? output : std::format("{}.{}", output, i));
    if (!source.empty()) renames.emplace_back(g.artifact(like.inputs.front()).path, source);
    if (!like.depfile.empty()) renames.emplace_back(like.depfile, output + ".d");
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(like.argv.front());
    for (std::size_t i = 1; i < like.argv.size(); ++i) {
        std::string arg = like.argv[i];
        if (arg.find("-ftime-trace") != std::string::npos || arg == "/showIncludes") continue;
        // Whole arguments, or the "/Fo<object>" and "/Fp<precompiled header>" forms.
        for (const auto& [from, to] : renames)
            if (arg == from || arg == "/Fo" + from || arg == "/Fp" + from) {
                arg.replace(arg.size() - from.size(), from.size(), to);
                break;
            }
        spec.args.push_back(std::move(arg));
    }
    const bool cl = g.meta().family == toolchain::Family::ClangCl;
    for (const auto& f : extra) spec.args.push_back((cl ? "/clang:" : "") + f);
    spec.env = exec::ninjaEnvironment(g);
    spec.cwd = platform::fromUtf8(g.meta().root);
    spec.captureOutput = true;
    return spec;
}

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

// Fewer repeats cannot pay for the extra source file.
constexpr std::size_t kMinCompiles = 3;
constexpr std::uint64_t kMinMicros = 10'000;
constexpr std::string_view kProbe = "windhover_probe.cpp";

using Traces = std::map<std::uint32_t, profile::CompileTrace>;

// What the last traced build tells, shared by all targets.
struct Build {
    const graph::Graph* g = nullptr;
    std::vector<profile::TemplateUse> uses;
    std::map<std::string, std::set<std::uint32_t>> includers;  // project header -> compiles that read it
};

struct Pick {
    const profile::TemplateUse* use = nullptr;
    std::string header;  // absolute: gets the `extern template` line
    std::uint64_t us = 0;
    std::size_t compiles = 0;  // that include the header and repeat the instantiation
};

bool under(std::string_view path, std::string_view dir) { return fp::relativeTo(path, dir, kWindows) != path; }

// The weak functions of each traced object, demangled ("int f<int>(int)").
std::map<std::uint32_t, std::vector<std::string>> weakFunctions(const graph::Graph& g, const Traces& traces) {
    std::map<std::uint32_t, std::vector<std::string>> out;
    // Microsoft-mangled names demangle with calling conventions; class
    // templates (named by the trace itself) are all that clang-cl gets.
    if (g.meta().family != toolchain::Family::Clang) return out;
    auto nm = platform::findOnPath("nm");
    if (!nm) nm = platform::findOnPath("llvm-nm");
    if (!nm) {
        diag::info("templates: nm is not on PATH; only class templates are considered");
        return out;
    }
    std::vector<std::uint32_t> ids;
    for (const auto& [a, _] : traces) ids.push_back(a), out[a];
    parallel(ids.size(), [&](std::size_t i) {
        platform::ProcessSpec spec;
        spec.exe = *nm;
        spec.args = {"-C", "--defined-only", g.artifact(g.actions()[ids[i]].outputs.front()).path};
        spec.captureOutput = true;
        const auto r = platform::runProcess(spec);
        if (!r || r->exitCode != 0) return;
        auto& names = out.at(ids[i]);
        std::string_view rest = r->output;
        while (!rest.empty()) {
            const auto nl = rest.find('\n');
            const auto line = rest.substr(0, nl);
            if (const auto w = line.find(" W "); w != std::string_view::npos) names.emplace_back(line.substr(w + 3));
            if (nl == std::string_view::npos) break;
            rest.remove_prefix(nl + 1);
        }
    });
    return out;
}

std::optional<Build> analyze(Session& s, const graph::Graph& g, const Traces& traces) {
    Build b;
    b.g = &g;
    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return std::nullopt;
    }
    exec::Tools tools{*ninja, ""};
    if (auto self = platform::executablePath()) tools.self = platform::toUtf8(*self);
    auto deps = exec::recordedDeps(g, tools, {});
    if (!deps) {
        s.report(deps.error());
        return std::nullopt;
    }
    std::map<std::string, std::uint32_t> byOutput;
    for (std::uint32_t i = 0; i < g.actions().size(); ++i)
        if (g.actions()[i].kind == graph::ActionKind::Compile && !g.actions()[i].outputs.empty())
            byOutput[g.artifact(g.actions()[i].outputs.front()).path] = i;
    const std::string& root = g.meta().root;
    for (const auto& d : *deps) {
        const auto a = byOutput.find(fp::joinPath(root, d.output));
        if (a == byOutput.end()) continue;
        for (const auto& in : d.inputs) {
            const std::string path = fp::joinPath(root, in);
            if (under(path, root) && !under(path, root + "/out") && !under(path, root + "/.windhover"))
                b.includers[path].insert(a->second);
        }
    }
    b.uses = profile::templateUses(traces, weakFunctions(g, traces));
    // Leave out what a project header already declares.
    std::set<std::string> declared;
    for (const auto& [h, _] : b.includers)
        if (auto text = platform::readFile(platform::fromUtf8(h)))
            for (auto& d : profile::externTemplates(*text)) declared.insert(std::move(d));
    std::erase_if(b.uses, [&](const profile::TemplateUse& u) { return declared.contains(profile::squeeze("template " + u.decl)); });
    return b;
}

// Does every program or shared library with an object that includes the
// header also link `target`, where the instantiations will be?
bool linkedWherever(const graph::Graph& g, std::uint32_t target, const std::set<std::uint32_t>& compiles) {
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Link) continue;
        bool needs = false, has = a.target == target;
        auto visit = [&](auto&& self, const graph::Action& step) -> void {
            for (auto id : step.inputs) {
                const auto producer = g.producerOf(id);
                if (!producer.valid()) continue;
                const auto& p = g.action(producer);
                if (p.target == target && p.kind != graph::ActionKind::Compile) has = true;
                if (p.kind == graph::ActionKind::Compile) needs |= compiles.contains(producer.v);
                else if (p.kind == graph::ActionKind::Archive) self(self, p);
            }
        };
        visit(visit, a);
        if (needs && !has) return false;
    }
    return true;
}

// The uses that compile as explicit instantiations after `header` alone.
std::set<std::size_t> probe(const graph::Graph& g, const graph::Action& like, const std::string& header,
                            std::vector<std::size_t> uses, const std::vector<profile::TemplateUse>& all, const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string file = fp::normalizePath(platform::toUtf8(dir / kProbe));
    const auto spec = compileLike(g, like, file + ".o", file,
                                  {"-fsyntax-only", "-w", "-ferror-limit=0", "-ftemplate-backtrace-limit=0",
                                   "-fno-caret-diagnostics", "-fno-color-diagnostics"});
    // An error can hide the next one (Clang reports a broken instantiation
    // once), so repeat without the failed lines until nothing fails.
    while (!uses.empty()) {
        std::string text = std::format("#include \"{}\"\n", header);
        for (auto u : uses) text += std::format("template {};\n", all[u].decl);
        if (!platform::atomicWrite(dir / kProbe, text)) return {};
        const auto r = platform::runProcess(spec);
        if (!r) return {};
        if (r->exitCode == 0) return {uses.begin(), uses.end()};
        const auto failed = profile::probeErrorLines(r->output, kProbe);
        if (!failed || failed->empty()) return {};
        const std::size_t before = uses.size();
        for (auto line = failed->rbegin(); line != failed->rend(); ++line)
            if (*line >= 2 && *line - 2 < uses.size()) uses.erase(uses.begin() + static_cast<std::ptrdiff_t>(*line - 2));
        if (uses.size() == before) return {};
    }
    return {};
}

// The folders whose headers belong to a target, absolute.
std::vector<std::string> ownFolders(const Session& s, const manifest::Target& t) {
    const std::string base = fp::normalizePath(platform::toUtf8(t.origin ? t.origin->dir : s.manifest->dir));
    std::vector<std::string> out;
    for (const auto* u : {&t.publicUsage, &t.privateUsage, &t.interfaceUsage})
        for (const auto& i : u->includes) out.push_back(fp::joinPath(base, i.value));
    for (const auto& p : t.sources) out.push_back(fp::joinPath(base, literalDir(p.value)));
    return out;
}

// A C++ compile of the target to copy flags from, or nullptr.
const graph::Action* cxxCompile(const graph::Graph& g, std::uint32_t target, const Traces& traces) {
    for (const auto& [a, _] : traces) {
        const auto& c = g.actions()[a];
        if (c.target == target && c.rspPath.empty() && !c.inputs.empty() &&
            std::ranges::any_of(c.argv, [](const std::string& x) { return x.starts_with("-std=c++") || x.starts_with("/std:c++"); }))
            return &c;
    }
    return nullptr;
}

// The most headers tried per template (one compile each, shared by the
// templates that try the same header).
constexpr std::size_t kMaxTries = 8;

// What each target can instantiate once, most expensive first. Every template
// goes to one header: of those that most of its time comes through, the one
// that the fewest other files include and that can declare it on its own.
std::map<std::string, std::vector<Pick>> findPicks(const Session& s, const Build& b, const Traces& traces) {
    const graph::Graph& g = *b.g;
    struct Owner {
        const manifest::Target* target;
        std::uint32_t id;
        std::vector<std::string> folders;
        const graph::Action* like;
    };
    std::vector<Owner> owners;
    for (const auto& t : s.manifest->targets)
        for (std::uint32_t id = 0; id < g.targets().size(); ++id)
            if (g.targets()[id].name == t.name.value)
                if (const auto* like = cxxCompile(g, id, traces)) owners.push_back({&t, id, ownFolders(s, t), like});

    struct Header {
        const std::string* path;
        const std::set<std::uint32_t>* compiles;
        std::optional<const Owner*> owner;  // looked up once; nullptr: cannot be used
    };
    std::vector<Header> headers;
    for (const auto& [path, compiles] : b.includers)
        if (compiles.size() >= kMinCompiles) headers.push_back({&path, &compiles, std::nullopt});
    auto ownerOf = [&](Header& h) {
        if (h.owner) return *h.owner;
        h.owner = nullptr;
        const auto text = platform::readFile(platform::fromUtf8(*h.path));
        if (!text || !profile::addToHeader(*text, "//", "")) return *h.owner;  // no include guard
        for (const auto& o : owners) {
            if (!std::ranges::any_of(o.folders, [&](const std::string& d) { return under(*h.path, d); })) continue;
            // A DLL exports nothing by itself, so there only its own files can share.
            if (kWindows && g.targets()[o.id].kind == model::TargetKind::SharedLibrary &&
                std::ranges::any_of(*h.compiles, [&](std::uint32_t a) { return g.actions()[a].target != o.id; }))
                continue;
            if (!linkedWherever(g, o.id, *h.compiles)) continue;
            h.owner = &o;
            break;
        }
        return *h.owner;
    };

    struct Option {
        std::size_t header;
        std::uint64_t us;
        std::size_t compiles;
    };
    struct Search {
        std::size_t use;
        std::vector<Option> options;  // best first
        std::size_t at = 0, tries = 0;
    };
    std::vector<Search> searches;
    for (std::size_t u = 0; u < b.uses.size(); ++u) {
        if (b.uses[u].us.size() < kMinCompiles) continue;
        Search search{u, {}};
        for (std::size_t h = 0; h < headers.size(); ++h) {
            Option o{h, 0, 0};
            for (const auto& [a, us] : b.uses[u].us)
                if (headers[h].compiles->contains(a)) o.us += us, ++o.compiles;
            if (o.compiles >= kMinCompiles && o.us >= kMinMicros) search.options.push_back(o);
        }
        std::ranges::stable_sort(search.options, [&](const Option& x, const Option& y) {
            return x.us != y.us ? x.us > y.us : headers[x.header].compiles->size() < headers[y.header].compiles->size();
        });
        searches.push_back(std::move(search));
    }

    std::map<std::string, std::vector<Pick>> picks;
    const fs::path scratch = platform::fromUtf8(g.meta().buildDir) / "templates-probe";
    while (true) {
        std::map<std::size_t, std::vector<Search*>> round;  // header -> searches that try it now
        for (auto& x : searches) {
            while (x.at < x.options.size() && !ownerOf(headers[x.options[x.at].header])) ++x.at;
            if (x.at < x.options.size() && x.tries++ < kMaxTries) round[x.options[x.at].header].push_back(&x);
        }
        if (round.empty()) break;
        std::vector<std::pair<std::size_t, std::vector<Search*>>> work(round.begin(), round.end());
        std::vector<std::set<std::size_t>> ok(work.size());
        parallel(work.size(), [&](std::size_t i) {
            std::vector<std::size_t> uses;
            for (const auto* x : work[i].second) uses.push_back(x->use);
            const auto& h = headers[work[i].first];
            ok[i] = probe(g, *(*h.owner)->like, *h.path, uses, b.uses, scratch / std::to_string(i));
        });
        for (std::size_t i = 0; i < work.size(); ++i)
            for (auto* x : work[i].second) {
                const auto& o = x->options[x->at++];
                if (!ok[i].contains(x->use)) continue;
                const auto& h = headers[o.header];
                picks[(*h.owner)->target->name.value].push_back({&b.uses[x->use], *h.path, o.us, o.compiles});
                x->at = x->options.size();
            }
    }
    std::error_code ec;
    fs::remove_all(scratch, ec);
    for (auto& [_, list] : picks)
        std::ranges::stable_sort(list, [](const Pick& x, const Pick& y) { return x.us > y.us; });
    return picks;
}

std::string table(const std::vector<Pick>& picks, const std::string& target, const std::string& config, const std::string& root) {
    std::string out = std::format("Templates that '{}' can instantiate once ({}):\n  {:>9}  {:>8}  {}\n", target, config, "total",
                                  "compiles", "template");
    std::uint64_t saved = 0;
    for (const auto& p : picks) {
        out += std::format("  {:>9}  {:>8}  {}  ({})\n", profile::formatDuration(p.us / 1000), p.compiles, p.use->decl,
                           fp::relativeTo(p.header, root, kWindows));
        saved += p.us / p.compiles * (p.compiles - 1);
    }
    return out + std::format("  (at most {} less template work; inline functions, which include those defined inside a\n"
                             "   class, are still instantiated everywhere and only their code generation is saved)\n",
                             profile::formatDuration(saved / 1000));
}

// What an edit does to compile times.
struct Gain {
    std::string failure;       // a file that no longer compiles, and why ("" = none)
    std::size_t files = 0;     // that include an edited header
    std::size_t sampled = 0;   // of those, compiled with and without the edit
    std::uint64_t before = 0;  // all `files`, us, from the traced build
    std::int64_t saved = 0;    // of that, scaled from the sample, less the new source's own compile
};

// Compiles up to 6 of the files that include an edited header with and
// without the edit, both at once so that they see the same load, 3 times
// each, and compares the fastest runs. Nothing in the project changes:
// Clang reads the headers from `scratch` through a file system overlay.
std::optional<Gain> measure(const graph::Graph& g, const Build& b, const Traces& traces, const std::map<std::string, std::string>& headers,
                            const std::string& source, const graph::Action& like, const fs::path& scratch) {
    std::set<std::uint32_t> files;
    std::string overlay[2];
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const std::string dir = fp::normalizePath(platform::toUtf8(scratch));
    std::size_t n = 0;
    for (const auto& [path, edited] : headers) {
        files.insert(b.includers.at(path).begin(), b.includers.at(path).end());
        const auto old = platform::readFile(platform::fromUtf8(path));
        if (!old) return std::nullopt;
        for (int v : {0, 1}) {
            const std::string copy = std::format("{}/{}-{}.h", dir, n, v);
            if (!platform::atomicWrite(platform::fromUtf8(copy), v ? edited : *old)) return std::nullopt;
            overlay[v] += std::format("{}{{\"type\": \"file\", \"name\": \"{}\", \"external-contents\": \"{}\"}}", n ? ",\n" : "", path, copy);
        }
        ++n;
    }
    for (int v : {0, 1})
        if (!platform::atomicWrite(scratch / std::format("overlay-{}.yaml", v),
                                   std::format("{{\"version\": 0, \"use-external-names\": false, \"case-sensitive\": {}, \"roots\": [\n{}\n]}}\n",
                                               !kWindows, overlay[v])))
            return std::nullopt;
    Gain gain;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> bySize;
    for (auto a : files)
        if (const auto t = traces.find(a); t != traces.end() && g.actions()[a].rspPath.empty()) {
            bySize.emplace_back(t->second.totalUs, a);
            gain.before += t->second.totalUs;
        }
    if (bySize.empty()) return std::nullopt;
    std::ranges::sort(bySize);
    gain.files = bySize.size();
    gain.sampled = std::min<std::size_t>(6, bySize.size());

    // Runs one compile; the time in us, or nullopt after noting the failure.
    auto run = [&](const graph::Action& a, const std::string& src, int v, std::string& failure) -> std::optional<std::uint64_t> {
        const auto spec = compileLike(g, a, std::format("{}/out-{}.o", dir, v), src, {std::format("-ivfsoverlay{}/overlay-{}.yaml", dir, v)});
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = platform::runProcess(spec);
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        if (r && r->exitCode == 0) return static_cast<std::uint64_t>(us);
        failure = r ? r->output : r.error().message;
        return std::nullopt;
    };
    std::uint64_t sum[2] = {0, 0};
    for (std::size_t i = 0; i < gain.sampled; ++i) {
        // Evenly spaced from the quickest to the slowest file.
        const auto& a = g.actions()[bySize[(2 * i + 1) * bySize.size() / (2 * gain.sampled)].second];
        std::uint64_t best[2] = {UINT64_MAX, UINT64_MAX};
        for (int round = 0; round < 3; ++round) {
            std::optional<std::uint64_t> us[2];
            std::string failure[2];
            parallel(2, [&](std::size_t v) { us[v] = run(a, "", static_cast<int>(v), failure[v]); });
            if (!us[0]) return std::nullopt;  // does not compile as it is either
            if (!us[1]) {
                gain.failure = std::format("{}\n{}", a.description, failure[1]);
                return gain;
            }
            for (int v : {0, 1}) best[v] = std::min(best[v], *us[v]);
        }
        sum[0] += best[0];
        sum[1] += best[1];
    }
    const std::string extra = dir + "/instantiations.cpp";
    if (!platform::atomicWrite(platform::fromUtf8(extra), source)) return std::nullopt;
    const auto own = run(like, extra, 1, gain.failure);
    if (!own) return gain;
    const double share = 1.0 - static_cast<double>(sum[1]) / static_cast<double>(sum[0]);
    // The new source is scaled to the traced build's speed, like the rest.
    double sampledBefore = 0;
    for (std::size_t i = 0; i < gain.sampled; ++i)
        sampledBefore += static_cast<double>(bySize[(2 * i + 1) * bySize.size() / (2 * gain.sampled)].first);
    const double scale = sampledBefore / static_cast<double>(sum[0]);
    gain.saved = static_cast<std::int64_t>(share * static_cast<double>(gain.before) - scale * static_cast<double>(*own));
    return gain;
}

// Files changed by --apply, with what they held before.
class Edits {
public:
    bool write(Session& s, const fs::path& file, const std::string& text) {
        std::optional<std::string> old;
        if (platform::statFile(file).exists) {
            auto t = platform::readFile(file);
            if (!t) {
                s.report(t.error());
                return false;
            }
            old = std::move(*t);
        }
        if (auto w = platform::atomicWrite(file, text); !w) {
            s.report(w.error());
            return false;
        }
        before_.try_emplace(file, std::move(old));
        return true;
    }
    void undo(Session& s) {
        for (const auto& [file, text] : before_) {
            std::error_code ec;
            if (!text) fs::remove(file, ec);
            else if (auto w = platform::atomicWrite(file, *text); !w) s.report(w.error());
        }
        before_.clear();
    }
    [[nodiscard]] const std::map<fs::path, std::optional<std::string>>& files() const { return before_; }

private:
    std::map<fs::path, std::optional<std::string>> before_;
};

// Adds `file` to the `sources = [` line of [target.<name>]; nullopt when there is none.
std::optional<std::string> addSource(std::string_view manifest, const std::string& name, const std::string& file) {
    std::string out;
    bool inside = false, done = false;
    while (!manifest.empty()) {
        const auto nl = manifest.find('\n');
        std::string line(manifest.substr(0, nl == std::string_view::npos ? nl : nl + 1));
        manifest.remove_prefix(line.size());
        const std::string t = trim(std::string_view(line).substr(0, line.find_first_of("#\n")));
        if (t.starts_with('[')) inside = t == std::format("[target.{}]", name) || t == std::format("[target.\"{}\"]", name);
        const auto open = line.find('[');
        if (inside && !done && open != std::string::npos && profile::squeeze(t).starts_with("sources=[")) {
            line.insert(open + 1, std::format("\"{}\", ", file));
            done = true;
        }
        out += line;
    }
    if (!done) return std::nullopt;
    return out;
}

bool compiles(const graph::Graph& g, const std::string& source) {
    return std::ranges::any_of(g.actions(), [&](const graph::Action& a) {
        if (a.kind != graph::ActionKind::Compile) return false;
        auto isIt = [&](graph::ArtifactId id) { return g.artifact(id).path == source; };
        return std::ranges::any_of(a.inputs, isIt) || (a.unity && std::ranges::any_of(a.implicitInputs, isIt));
    });
}

int apply(Session& s, const BuildOptions& o, const std::string& cfg, const manifest::Target& t, const std::vector<Pick>& picks,
          const Build& b, const Traces& traces) {
    const std::string name = t.name.value;
    const std::string root = b.g->meta().root;
    const fs::path manifestDir = t.origin ? t.origin->dir : s.manifest->dir;
    const std::string dir = t.sources.empty() ? std::string() : literalDir(t.sources.front().value);
    const std::string rel = (dir.empty() ? "" : dir + "/") + name + "_templates.cpp";
    const fs::path source = manifestDir / platform::fromUtf8(rel);
    const std::string marker = std::format("// Instantiated once, in {}_templates.cpp (`wind templates --apply`):", name);
    const std::string title = std::format("// Template instantiations shared by the users of target {}, written by\n"
                                          "// `wind templates --apply`. Each one is declared `extern template` in a header.\n", name);
    Edits edits;
    auto fail = [&](int rc) {
        edits.undo(s);
        return rc;
    };

    // Headers: `extern template` lines.
    std::map<std::string, std::string> perHeader;
    for (const auto& p : picks) perHeader[p.header] += std::format("extern template {};\n", p.use->decl);
    // The source: includes first, then the instantiations.
    std::string includes, body;
    if (platform::statFile(source).exists) {
        auto text = platform::readFile(source);
        // Older ones name the program as it was called then.
        for (const std::string_view old : {"kestrel", "cmakeplus"})
            if (const auto at = text ? text->find(std::format("`{} templates", old)) : std::string::npos; at < title.size())
                text->replace(at + 1, old.size(), "wind");
        if (!text || !text->starts_with(title)) {
            diag::write(diag::Stream::Err, std::format("error: '{}' exists and was not written by windhover; move it away first\n", rel));
            return kUsage;
        }
        std::string_view rest = std::string_view(*text).substr(title.size());
        while (!rest.empty()) {
            const auto nl = rest.find('\n');
            const std::string line = trim(rest.substr(0, nl));
            if (line.starts_with("#include")) includes += line + "\n";
            else if (!line.empty()) body += line + "\n";
            if (nl == std::string_view::npos) break;
            rest.remove_prefix(nl + 1);
        }
    }
    std::map<std::string, std::string> headers;  // absolute -> edited text
    std::string absolute;  // the includes for a copy of the source elsewhere
    for (const auto& [header, block] : perHeader) {
        const fs::path file = platform::fromUtf8(header);
        auto text = platform::readFile(file);
        auto edited = text ? profile::addToHeader(*text, marker, block) : std::nullopt;
        if (!edited) return kInternal;
        headers[header] = std::move(*edited);
        absolute += std::format("#include \"{}\"\n", header);
        const std::string inc = std::format("#include \"{}\"\n",
                                            fp::normalizePath(platform::toUtf8(file.lexically_relative(fs::absolute(source).lexically_normal().parent_path()))));
        if (includes.find(inc) == std::string::npos) includes += inc;
    }
    std::string added;
    for (const auto& p : picks) added += std::format("template {};\n", p.use->decl);

    // Worth it? Find out before touching anything.
    const graph::Graph& g = *b.g;
    std::uint32_t id = 0;
    while (g.targets()[id].name != name) ++id;
    diag::info("templates: compiling some of the affected files with and without the edit");
    const fs::path scratch = platform::fromUtf8(g.meta().buildDir) / "templates-probe";
    const auto gain = measure(g, b, traces, headers, absolute + added, *cxxCompile(g, id, traces), scratch);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    if (!gain) {
        diag::write(diag::Stream::Err, "error: could not compile the affected files to measure the edit; nothing was changed\n");
        return kInternal;
    }
    if (!gain->failure.empty()) {
        diag::write(diag::Stream::Err, std::format("{}\nerror: this fails to compile with the shared instantiations; nothing was changed\n", gain->failure));
        return kBuildFailed;
    }
    const std::string sample = std::format("measured on {} of the {} files that include the edited header{}", gain->sampled, gain->files,
                                           headers.size() == 1 ? "" : "s");
    // Below 1% it could be noise.
    if (gain->saved * 100 < static_cast<std::int64_t>(gain->before)) {
        diag::write(diag::Stream::Out, std::format("\nno measurable gain ({}); nothing was changed\n", sample));
        return kOk;
    }
    for (const auto& [header, text] : headers)
        if (!edits.write(s, platform::fromUtf8(header), text)) return fail(kInternal);
    if (!edits.write(s, source, title + includes + "\n" + body + added)) return fail(kInternal);

    // The target's sources patterns usually match the new file; else list it.
    auto p = prepare(s, cfg);
    if (!p) return fail(kInternal);
    if (!compiles(*p->graph, fp::normalizePath(platform::toUtf8(fs::absolute(source))))) {
        const fs::path file = manifestDir / manifest::manifestName(manifestDir);
        auto text = platform::readFile(file);
        const auto edited = text ? addSource(*text, name, rel) : std::nullopt;
        if (!edited) {
            diag::write(diag::Stream::Err, std::format("error: no sources = [...] line under [target.{}] in {} to add {} to; nothing was changed\n",
                                                       name, platform::toUtf8(file), rel));
            return fail(kUsage);
        }
        if (!edits.write(s, file, *edited) || !loadProject(s)) return fail(kInternal);
    }

    diag::info("templates: building with the edit to check it");
    if (const int rc = cmdBuild(s, o); rc != kOk) {
        edits.undo(s);
        diag::write(diag::Stream::Err, "error: the build fails with the shared instantiations; every file is back as it was\n");
        return rc;
    }
    std::string out = std::format("\nabout {} less compile time per full build, of {} in those files ({}% less; {})\n",
                                  profile::formatDuration(static_cast<std::uint64_t>(gain->saved) / 1000), profile::formatDuration(gain->before / 1000),
                                  gain->saved * 100 / static_cast<std::int64_t>(gain->before), sample);
    for (const auto& [file, old] : edits.files())
        out += std::format("{} {}\n", old ? "edited" : "wrote", fp::relativeTo(fp::normalizePath(platform::toUtf8(fs::absolute(file))),
                                                                              root, kWindows));
    diag::write(diag::Stream::Out, out + "Build your other configurations and platforms too: another compiler or standard library\n"
                                         "can reject an explicit instantiation that this one accepts.\n");
    return kOk;
}

}  // namespace

int cmdShareFunctions(Session& s, const BuildOptions& o) {
    const std::string cfg = o.config.value_or(model::configNames(*s.manifest).front());
    const fs::path file = sharedFunctionsFile(s, cfg);
    const std::string name = platform::toUtf8(file.filename());
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    if (!p->toolchain->supportsSharedFunctions()) {
        diag::write(diag::Stream::Err, std::format("error: {} cannot leave out functions that another file compiles; this needs Windhover Clang "
                                                   "(`wind toolchain install`)\n", p->toolchain->describe()));
        return kUsage;
    }
    // The owners are chosen from objects that hold everything they use.
    Edits edits;
    for (const auto& f : {file, keptFunctionsFile(s, cfg)})
        if (platform::statFile(f).exists && !edits.write(s, f, "")) return kInternal;
    const auto build = [&]() -> int {
        const int rc = cmdBuild(s, o);
        if (rc == kOk && !(p = prepare(s, cfg))) return kInternal;
        return rc;
    };
    const auto objectBytes = [&] {
        std::uint64_t n = 0;
        for (const auto& a : p->graph->actions())
            if (a.kind == graph::ActionKind::Compile) n += platform::statFile(platform::fromUtf8(p->graph->artifact(a.outputs.front()).path)).size;
        return n;
    };
    if (const int rc = build(); rc != kOk) {
        edits.undo(s);
        return rc;
    }
    const auto before = objectBytes();
    auto owned = exec::shareFunctions(*p->graph);
    if (owned.empty()) {
        std::error_code ec;
        fs::remove(file, ec);
        diag::write(diag::Stream::Out, std::format("nothing to share in '{}': it needs unoptimized C++ code, and functions that several files of "
                                                   "a target repeat\n", cfg));
        return kOk;
    }
    const auto write = [&] {
        return edits.write(s, file, std::format("# Written by `wind templates --share -c {}`: which object compiles the inline functions and\n"
                                          "# template instantiations that several files use. Run it again now and then; delete the file to stop.\n", cfg) +
                              graph::serializeFunctions(owned));
    };
    for (int round = 0;; ++round) {
        if (!write()) {
            edits.undo(s);
            return kInternal;
        }
        if (const int rc = build(); rc != kOk) {
            edits.undo(s);
            diag::write(diag::Stream::Err, std::format("error: the build fails with shared functions; {} is back as it was\n", name));
            return rc;
        }
        // What the build had to repair, every clean build would.
        std::set<std::uint64_t> lost;
        if (const auto text = platform::readFile(keptFunctionsFile(s, cfg)))
            for (const auto& [_, f] : graph::parseFunctions(*text)) lost.insert(f.begin(), f.end());
        if (lost.empty() || round == 3) break;
        diag::verbose("templates: {} functions cannot be shared after all", lost.size());
        for (auto& [_, f] : owned) std::erase_if(f, [&](std::uint64_t h) { return lost.contains(h); });
        if (!edits.write(s, keptFunctionsFile(s, cfg), "")) return kInternal;
    }
    std::size_t functions = 0;
    for (const auto& [_, f] : owned) functions += f.size();
    diag::write(diag::Stream::Out, std::format("\nwrote {}: {} functions are now compiled once for all files that use them; the object files "
                                               "went from {:.1f} to {:.1f} MB\nCommit it, so that other checkouts use it too.\n",
                                               name, functions, static_cast<double>(before) / 1e6, static_cast<double>(objectBytes()) / 1e6));
    return kOk;
}

int cmdTemplates(Session& s, const BuildOptions& o, std::size_t top, bool applyIt) {
    const std::string cfg = o.config.value_or(model::configNames(*s.manifest).front());
    std::vector<const manifest::Target*> targets;
    for (const auto& t : s.manifest->targets)
        if (o.targets.empty() || t.name.value == o.targets.front()) targets.push_back(&t);
    if (targets.empty()) {
        diag::write(diag::Stream::Err, std::format("error: no target named '{}'\n", o.targets.empty() ? "" : o.targets.front()));
        return kUsage;
    }
    BuildOptions build = o;
    build.targets.clear();
    // Start from an up-to-date build, so that a failure or a slowdown is the edit's.
    if (applyIt)
        if (const int rc = cmdBuild(s, build); rc != kOk) return rc;
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    const auto traces = loadTimeTraces(*p->graph);
    if (traces.empty()) {
        diag::write(diag::Stream::Err, std::format("error: no traced compiles in '{}'; run `wind build -c {} --time-trace` first "
                                                   "(needs Clang or clang-cl)\n", cfg, cfg));
        return kUsage;
    }
    const auto b = analyze(s, *p->graph, traces);
    if (!b) return kInternal;
    auto found = findPicks(s, *b, traces);
    bool any = false;
    for (const auto* t : targets) {
        auto& picks = found[t->name.value];
        if (picks.empty()) continue;
        any = true;
        if (picks.size() > top) picks.resize(top);
        diag::write(diag::Stream::Out, table(picks, t->name.value, cfg, p->graph->meta().root));
        if (applyIt) return apply(s, build, cfg, *t, picks, *b, traces);
        diag::write(diag::Stream::Out, std::format("  run `wind templates {} --apply` to do it, build and measure\n\n", t->name.value));
    }
    if (!any)
        diag::write(diag::Stream::Out, std::format("no templates to share{}: none that {} or more compiles repeat, and that a header "
                                                   "of the target can declare\n",
                                                   o.targets.empty() ? "" : " in '" + o.targets.front() + "'", kMinCompiles));
    return kOk;
}

}  // namespace windhover::cli
