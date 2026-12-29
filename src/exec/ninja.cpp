#include <windhover/exec/helpers.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/graph/shared_functions.hpp>

#include <windhover/diag/log.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <format>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_set>

namespace windhover::exec {

namespace fs = std::filesystem;
using graph::ActionKind;

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

std::string rel(const graph::Graph& g, std::string_view path) {
    return fp::relativeTo(path, g.meta().root, kWindows);
}

std::string pathList(const graph::Graph& g, const std::vector<graph::ArtifactId>& ids) {
    std::string out;
    for (auto id : ids) {
        out += ' ';
        out += ninjaEscapePath(rel(g, g.artifact(id).path));
    }
    return out;
}

// The vendored Ninja keeps unchanged outputs' mtimes by
// itself (`preserve = 1`, third_party/ninja/PATCHES.md): no wrapper process
// per compile (Doc 19 P4b). On Windows the command keeps the wrapper, which
// Ninja leaves out when it can (its patches 11 and 13).
bool nativePreserve(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    if constexpr (kWindows) return false;
    if (tools.self.empty() || a.kind == ActionKind::Generate || a.cache != graph::ActionCache::None ||
        a.preserveIfEquivalent.empty() || a.preserveIfEquivalent != a.outputs)
        return false;
    if (g.meta().family == toolchain::Family::Msvc || g.meta().family == toolchain::Family::ClangCl) return false;
    return isVendoredNinja(tools);
}

// Whether GCC leaves the split debug information in the object, which it
// otherwise takes apart with two runs of objcopy per compile. The vendored
// Ninja (`dwo_link = 1`), or the cache wrapper, then makes the .dwo a second name of the object:
// linkers skip those sections, debuggers find them there.
bool dwoInObject(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    return a.kind == ActionKind::Compile && g.meta().family == toolchain::Family::Gcc && g.meta().compilerLauncher.empty() &&
           (nativePreserve(g, a, tools) || (a.cache == graph::ActionCache::Direct && isVendoredNinja(tools))) && a.restat && a.outputs.size() == 1 &&
           std::ranges::any_of(a.implicitOutputs, [&](auto o) { return g.artifact(o).path.ends_with(".dwo"); }) &&
           // These split the compile into steps that do not all get the option.
           std::ranges::none_of(a.argv, [](std::string_view x) {
               return x.starts_with("-save-temps") || x.starts_with("--save-temps") || x.starts_with("-flto") ||
                      x.starts_with("-specs") || x == "-no-integrated-cpp";
           });
}

// Whether an edit of this source may compile only the functions that it changed (`wind __edit`).
bool editsFunctions(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    return !g.meta().editPlugin.empty() && a.kind == ActionKind::Compile && !a.unity && a.restat && nativePreserve(g, a, tools) && a.inputs.size() == 1 &&
           a.outputs.size() == 1 && a.depfile == g.artifact(a.outputs.front()).path + ".d" && !graph::sharesFunctions(g) &&
           std::ranges::all_of(a.implicitOutputs, [&](auto o) { return g.artifact(o).path.ends_with(".dwo"); }) &&
           std::ranges::any_of(a.argv, [](std::string_view x) { return x.starts_with("-std=c++") || x.starts_with("-std=gnu++"); }) &&
           // What puts more into an object than its functions, or not all of them.
           std::ranges::none_of(a.argv, [](std::string_view x) {
               return (x.starts_with("-O") && x != "-O0") || x.starts_with("-fsanitize") || x.starts_with("-fprofile") || x.starts_with("-fcoverage") ||
                      x == "--coverage" || x.starts_with("-flto") || x.starts_with("-fmodule") || x.starts_with("-fplugin") || x.starts_with("-fpass-plugin") ||
                      x.starts_with("-save-temps") || x.starts_with("--save-temps") || x.starts_with("-finstrument") || x.starts_with("-fxray");
           });
}

}  // namespace

bool isVendoredNinja(const Tools& tools) {
    return !tools.self.empty() && platform::fromUtf8(tools.ninja).parent_path() == platform::fromUtf8(tools.self).parent_path();
}

std::vector<std::string> commandArgv(const graph::Graph& g, const graph::Action& a, const Tools& tools,
                                     std::size_t* wrapperArgs) {
    std::vector<std::string> argv;
    if (a.kind == ActionKind::Deploy) {
        argv = {tools.self, "__deploy-dlls", rel(g, g.artifact(a.inputs.at(0)).path),
                rel(g, g.artifact(a.outputs.at(0)).path), rel(g, a.depfile), "--"};
        for (const auto& d : a.argv) argv.push_back(rel(g, d));
        return argv;
    }
    // An internal command of this binary (`__elf-interface`, Doc 19 P8).
    if (a.kind == ActionKind::Copy && !a.argv.empty() && a.argv.front().starts_with("__")) {
        argv = {tools.self, a.argv.front()};
        for (std::size_t i = 1; i < a.argv.size(); ++i) argv.push_back(rel(g, a.argv[i]));
        return argv;
    }
    // Windhover's own cache (Doc 7): the wrapper looks the action up first.
    auto appendCacheWrapper = [&] {
        argv = {tools.self, "__cache", "--key", a.identity.hex(), "--log", rel(g, g.meta().buildDir + "/cache.log")};
        if (!g.meta().cacheRemote.empty()) {
            argv.insert(argv.end(), {"--remote", g.meta().cacheRemote});
            if (g.meta().cacheRemoteWritable) argv.push_back("--remote-write");
        }
        if (g.meta().cachePortable) argv.push_back("--portable");
        if (a.kind == ActionKind::Pch || graph::exportsModule(a)) argv.push_back("--pch");
        for (auto id : a.preserveIfEquivalent) {
            argv.push_back("--preserve");
            argv.push_back(rel(g, g.artifact(id).path));
        }
        if (a.cache == graph::ActionCache::Direct) {
            argv.push_back("--direct");
            for (const auto* list : {&a.inputs, &a.implicitInputs})
                for (auto id : *list) {
                    argv.push_back("--in");
                    argv.push_back(rel(g, g.artifact(id).path));
                }
            for (const auto* list : {&a.outputs, &a.implicitOutputs})
                for (auto id : *list) {
                    argv.push_back("--out");
                    argv.push_back(rel(g, g.artifact(id).path));
                }
            if (dwoInObject(g, a, tools)) argv.push_back("--dwo-link");
            if (a.hasDeps && a.depsStyle == toolchain::DepsStyle::MsvcShowIncludes) {
                argv.insert(argv.end(), {"--deps", "msvc", "--deps-prefix", g.meta().showIncludesPrefix});
            } else if (a.hasDeps && !a.depfile.empty()) {
                argv.insert(argv.end(), {"--deps", "gcc", "--depfile", rel(g, a.depfile), "--out", rel(g, a.depfile)});
            }
        } else {
            argv.push_back("--spec");
            argv.push_back(rel(g, cacheSpecPath(g, a)));
        }
        argv.push_back("--");
    };
    if (a.kind == ActionKind::Generate) {
        // Staged outputs are moved into place, unchanged ones keep their mtime.
        // A `cacheable` step runs inside the cache wrapper (Doc 7, Doc 10 §10.6).
        if (a.cache != graph::ActionCache::None) appendCacheWrapper();
        argv.push_back(tools.self);
        argv.push_back("__generate");
        if (!a.restat) argv.push_back("--always");
        for (std::size_t i = 0; i < a.outputs.size() && i < a.stagedOutputs.size(); ++i) {
            argv.push_back(rel(g, a.stagedOutputs[i]));
            argv.push_back(rel(g, g.artifact(a.outputs[i]).path));
        }
        argv.push_back("--");
        if (!a.argv.empty() && a.argv.front().starts_with("__")) argv.push_back(tools.self);  // __configure
    } else if (a.cache != graph::ActionCache::None) {
        appendCacheWrapper();
    } else if (!a.preserveIfEquivalent.empty() && !nativePreserve(g, a, tools)) {
        argv.push_back(tools.self);
        argv.push_back("__preserve-mtime");
        for (auto id : a.preserveIfEquivalent) argv.push_back(rel(g, g.artifact(id).path));
        argv.push_back("--");
    } else if (editsFunctions(g, a, tools)) {
        argv = {tools.self, "__edit", "--plugin", g.meta().editPlugin, "--out", rel(g, g.artifact(a.outputs.front()).path)};
        if (!a.implicitOutputs.empty()) argv.insert(argv.end(), {"--dwo", rel(g, g.artifact(a.implicitOutputs.front()).path)});
        argv.insert(argv.end(), {"--in", rel(g, g.artifact(a.inputs.front()).path), "--"});
    }
    const bool cached = a.cache != graph::ActionCache::None;
    if (wrapperArgs && !cached && a.kind != ActionKind::Generate) *wrapperArgs = argv.size();
    if (a.kind == ActionKind::Compile && !g.meta().compilerLauncher.empty())
        argv.push_back(g.meta().compilerLauncher);  // [cache] backend, e.g. sccache
    if (kWindows && a.removeOutputFirst) {  // no shell for commandFor's `rm -f`
        argv.insert(argv.end(), {tools.self, "__remove-first"});
        for (const auto* list : {&a.outputs, &a.implicitOutputs})
            for (auto id : *list) argv.push_back(rel(g, g.artifact(id).path));
        argv.push_back("--");
        if (wrapperArgs && !cached) *wrapperArgs = argv.size();
    }
    const std::size_t toolIndex = argv.size();
    argv.insert(argv.end(), a.argv.begin(), a.argv.end());
    // -Wp: past the driver, which would run objcopy.
    if (dwoInObject(g, a, tools)) std::ranges::replace(argv, "-gsplit-dwarf", "-Wp,-gsplit-dwarf");
    // Paths under the root are written relative to it: shorter command lines,
    // and the build tree can be moved together with the sources. Tool paths
    // stay absolute.
    for (std::size_t i = toolIndex + 1; i < argv.size(); ++i) {
        auto& x = argv[i];
        if (x.starts_with("/d1trimfile:")) continue;  // cl takes away just this, also the last slash
        if (fp::isAbsolutePath(x)) x = rel(g, x);
        // Include directories too: header deps then name generated headers by the
        // same relative path as the build edges that produce them.
        for (const char* prefix : {"/Fo", "/OUT:", "/IMPLIB:", "/PDB:", "@", "-I", "/I", "/external:I"}) {
            const std::string_view p(prefix);
            if (x.starts_with(p) && fp::isAbsolutePath(std::string_view(x).substr(p.size())))
                x = std::string(p) + rel(g, x.substr(p.size()));
        }
        // BMIs: -fmodule-output=<path>, -fmodule-file=<module>=<path>, /reference <module>=<path>.
        if (x.starts_with("-fmodule-") || argv[i - 1] == "/reference")
            if (const auto eq = x.find_last_of('='); eq != std::string::npos && fp::isAbsolutePath(std::string_view(x).substr(eq + 1)))
                x = x.substr(0, eq + 1) + rel(g, x.substr(eq + 1));
    }
    return argv;
}

namespace {

std::string commandFor(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    const auto argv = commandArgv(g, a, tools);
    if (a.kind == ActionKind::Deploy || (a.kind == ActionKind::Copy && !argv.empty() && argv.front() == tools.self))
        return platform::joinCommandLine(argv);
    std::string cmd;
    if (a.removeOutputFirst && !kWindows && !isVendoredNinja(tools)) {  // else `remove_first = 1`
        cmd = "rm -f";
        for (auto id : a.outputs) cmd += " " + platform::quoteArgPosix(rel(g, g.artifact(id).path));
        cmd += " && ";
    }
    cmd += platform::joinCommandLine(argv);
    return cmd;
}

}  // namespace

std::string ninjaCommand(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    std::string cmd = commandFor(g, a, tools);
    std::ranges::replace_if(cmd, [](char c) { return c == '\n' || c == '\r'; }, ' ');  // as ninjaEscapeValue
    return cmd;
}

std::uint64_t ninjaCommandHash(std::string_view command) {
    // MurmurHash64A with Ninja's seed (third_party/ninja/src/build_log.cc).
    constexpr std::uint64_t m = 0xc6a4a7935bd1e995ULL;
    constexpr int r = 47;
    std::uint64_t h = 0xDECAFBADDECAFBADULL ^ (command.size() * m);
    while (command.size() >= 8) {
        std::uint64_t k;
        std::memcpy(&k, command.data(), 8);
        k *= m;
        k ^= k >> r;
        k *= m;
        h ^= k;
        h *= m;
        command.remove_prefix(8);
    }
    if (!command.empty()) {
        for (std::size_t i = command.size(); i-- > 0;)
            h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(command[i])) << (8 * i);
        h *= m;
    }
    h ^= h >> r;
    h *= m;
    h ^= h >> r;
    return h;
}

std::string ninjaEscapePath(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '$' || c == ' ' || c == ':') out += '$';
        out += c;
    }
    return out;
}

std::string ninjaEscapeValue(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '$') out += '$';
        if (c == '\n' || c == '\r') {
            out += ' ';
            continue;
        }
        out += c;
    }
    return out;
}

std::uint64_t ltoLinksAtOnce(std::uint64_t cores, std::uint64_t memoryMiB, bool clangFull) {
    constexpr std::uint64_t kLinkMiB = 3584;
    std::uint64_t links = std::max<std::uint64_t>(1, cores / 4);
    if (clangFull) return std::max(links, std::min(cores, memoryMiB / kLinkMiB));
    if (cores > 1 && memoryMiB >= kLinkMiB * cores) links = std::max<std::uint64_t>(2, links);
    return links;
}

std::string emitNinja(const graph::Graph& g, const Tools& tools) {
    const auto& m = g.meta();
    std::string o;
    o += "# Generated by windhover. Do not edit: changes are overwritten on the next build.\n";
    o += std::format("# project: {}  config: {}  graph: {}\n\n", m.projectName, m.config, g.contentHash().hexPrefix(16));
    o += "ninja_required_version = 1.10\n";
    o += std::format("builddir = {}\n\n", ninjaEscapePath(rel(g, m.buildDir)));

    // Links can need a lot of memory, so not every core gets one. With the
    // vendored Ninja the pool holds half of the memory and each link counts
    // with what it may need: a library's edit relinks many small programs at
    // once. Otherwise a quarter of the cores link.
    const bool msvcDeps = m.family == toolchain::Family::Msvc || m.family == toolchain::Family::ClangCl;
    const std::uint64_t cores = std::max(1u, platform::hardwareConcurrency());
    const std::uint64_t memory = isVendoredNinja(tools) ? std::min<std::uint64_t>(platform::memoryMiB() / 2, 1 << 30) : 0;
    const bool byMemory = memory >= cores;
    const auto ltoFlag = [&](auto&& matches) {
        return std::ranges::any_of(g.actions(), [&](const graph::Action& a) {
            return a.kind == ActionKind::Compile && std::ranges::any_of(a.argv, matches);
        });
    };
    const bool lto = ltoFlag([](const std::string& x) { return x == "/GL" || x.starts_with("-flto"); });
    std::uint64_t links = std::max<std::uint64_t>(1, cores / 4);
    if (lto) links = ltoLinksAtOnce(cores, platform::memoryMiB(), ltoFlag([](const std::string& x) { return x == "-flto"; }));
    o += std::format("pool link\n  depth = {}\n\n", byMemory ? memory : links);

    // Compiles are most of the file, which Ninja reads in every build: what
    // nearly all of them share is in their rule, and a compile only names what
    // is different. compile_restat: early cutoff (Doc 18 L4). An object whose
    // content did not change keeps its mtime, so its archive and links do not
    // run. compile_preserve, compile_dwo: Ninja sees to that itself.
    enum { kPlain, kRestat, kPreserve, kDwo };
    const std::array<std::string_view, 4> compileRules{"compile", "compile_restat", "compile_preserve", "compile_dwo"};
    for (int r = kPlain; r <= kDwo; ++r) {
        if (r >= kPreserve && !isVendoredNinja(tools)) break;  // others reject these variables in a rule
        o += std::format("rule {}\n  command = $cmd\n  description = CXX $in\n", compileRules[r]);
        if (msvcDeps) {
            o += "  deps = msvc\n";
            if (!m.showIncludesPrefix.empty())
                o += std::format("  msvc_deps_prefix = {}\n", ninjaEscapeValue(m.showIncludesPrefix));
        } else {
            o += "  deps = gcc\n  depfile = $out.d\n";
        }
        if (r >= kRestat) o += "  restat = 1\n";
        if (r >= kPreserve) o += "  preserve = 1\n";
        if (r == kDwo) o += "  dwo_link = 1\n";
        o += "\n";
    }
    // `$in` and `$out` quote some names.
    const auto plain = [](std::string_view s) {
        return s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+-./") == std::string_view::npos;
    };
    o += "rule archive\n  command = $cmd\n  description = $desc\n\n";
    o += "rule link\n  command = $cmd\n  description = $desc\n\n";
    o += "rule link_restat\n  command = $cmd\n  description = $desc\n  restat = 1\n\n";
    o += "rule copy\n  command = $cmd\n  description = $desc\n\n";
    o += "rule generate\n  command = $cmd\n  description = $desc\n\n";
    o += "rule generate_restat\n  command = $cmd\n  description = $desc\n  restat = 1\n\n";
    o += "rule deploy\n  command = $cmd\n  description = $desc\n  restat = 1\n  deps = gcc\n  depfile = $depfile\n\n";

    const bool unity = std::ranges::any_of(g.actions(), [](const graph::Action& a) { return a.unity; });
    const bool sharing = graph::sharesFunctions(g);
    for (auto id : g.topoOrder()) {
        const auto& a = g.action(id);
        const bool compile = a.kind == ActionKind::Compile || a.kind == ActionKind::Pch;
        std::string rule;
        switch (a.kind) {
            case ActionKind::Compile:
            case ActionKind::Pch:
                rule = compileRules[!a.restat ? kPlain : !nativePreserve(g, a, tools) ? kRestat : dwoInObject(g, a, tools) ? kDwo : kPreserve];
                break;
            case ActionKind::Archive: rule = "archive"; break;
            case ActionKind::Link: rule = a.restat ? "link_restat" : "link"; break;
            case ActionKind::Copy: rule = a.restat ? "generate_restat" : "copy"; break;
            case ActionKind::Stamp: rule = "phony"; break;
            case ActionKind::Generate: rule = a.restat ? "generate_restat" : "generate"; break;
            case ActionKind::Deploy: rule = "deploy"; break;
        }
        o += "build" + pathList(g, a.outputs);
        if (!a.implicitOutputs.empty()) o += " |" + pathList(g, a.implicitOutputs);
        o += ": " + rule + pathList(g, a.inputs);
        std::vector<graph::ArtifactId> implicit = a.implicitInputs;
        if (!implicit.empty()) o += " |" + pathList(g, implicit);
        if (!a.orderOnly.empty()) o += " ||" + pathList(g, a.orderOnly);
        o += "\n";
        if (a.kind != ActionKind::Stamp) {
            o += "  cmd = " + ninjaEscapeValue(commandFor(g, a, tools)) + "\n";
            const std::string in = a.inputs.size() == 1 ? rel(g, g.artifact(a.inputs.front()).path) : std::string();
            if (!compile) o += "  desc = " + ninjaEscapeValue(a.description) + "\n";
            else if (!plain(in) || a.description != "CXX " + in) o += "  description = " + ninjaEscapeValue(a.description) + "\n";
        }
        if (const std::string dep = a.depfile.empty() ? std::string() : rel(g, a.depfile);
            !dep.empty() && !(compile && a.outputs.size() == 1 && plain(dep) && dep == rel(g, g.artifact(a.outputs.front()).path) + ".d"))
            o += "  depfile = " + ninjaEscapeValue(dep) + "\n";
        if (!a.pool.empty()) o += "  pool = " + a.pool + "\n";
        if (byMemory && a.pool == "link") {
            const bool incremental = std::ranges::any_of(a.implicitOutputs, [&](auto o) { return g.artifact(o).path.ends_with(".ilk"); });
            // The more links of link.exe run at once, the more often it gives up on an
            // incremental link ("precompiled types found; performing full link").
            const bool ltoLink = lto && (msvcDeps || a.rspContent.find("\n-flto") != std::string::npos);
            const std::uint64_t atOnce = ltoLink ? links : incremental ? std::min<std::uint64_t>(2, cores) : cores;
            o += std::format("  link_memory = {}\n", memory / atOnce);
        }
        if (nativePreserve(g, a, tools) && !(compile && a.restat)) o += "  preserve = 1\n";
        if (sharing && a.kind == ActionKind::Link) o += "  unity = shared\n";
        else if (a.unity || ((unity || g.meta().componentAuto) && a.kind == ActionKind::Link)) o += "  unity = 1\n";
        else if (a.projectPch) o += "  unity = pch\n";
        if (a.removeOutputFirst && !kWindows && isVendoredNinja(tools)) o += "  remove_first = 1\n";
        // Ninja writes the archive itself where that needs no ar (PATCHES.md).
        if (graph::isThinArchive(a) && isVendoredNinja(tools))
            o += "  thin_archive = 1\n";
        // Not with /Brepro or /LTCG, nor for a library that goes into the cache.
        if (a.kind == ActionKind::Archive && msvcDeps && a.argv.size() == 3 && a.cache == graph::ActionCache::None && isVendoredNinja(tools))
            o += "  coff_library = 1\n";
        std::size_t wrapperArgs = 0;
        auto argv = commandArgv(g, a, tools, &wrapperArgs);
        if (wrapperArgs > 0) {  // our Ninja skips it when no output exists (PATCHES.md)
            argv.resize(wrapperArgs);
            o += "  wrapper = " + ninjaEscapeValue(platform::joinCommandLine(argv)) + "\n";
            // And with outputs, where one of these says all that the wrapper does.
            if (kWindows && isVendoredNinja(tools)) {
                if (!a.removeOutputFirst && a.preserveIfEquivalent == a.outputs) o += "  preserve = 1\n";
                if (a.removeOutputFirst && a.preserveIfEquivalent.empty()) o += "  remove_first = 1\n";
            }
        }
        o += "\n";
    }

    // `all` covers every target's outputs.
    o += "build all: phony";
    for (const auto& t : g.targets())
        for (auto out : t.outputs) o += " " + ninjaEscapePath(rel(g, g.artifact(out).path));
    o += "\ndefault all\n";
    return o;
}

std::string cacheSpecPath(const graph::Graph& g, const graph::Action& a) {
    if (a.cache != graph::ActionCache::Declared) return {};
    return g.meta().buildDir + "/cache-spec/" + a.identity.hexPrefix(24) + ".txt";
}

namespace {

std::string cacheSpecText(const graph::Graph& g, const graph::Action& a) {
    std::string o;
    std::unordered_set<std::uint32_t> all;
    for (const auto* list : {&a.inputs, &a.implicitInputs})
        for (auto id : *list) all.insert(id.v);
    // A thin archive only names its members: with those among the inputs, the
    // step that made it stands for its content, which `fetch` does not have.
    const auto producer = [&](graph::ArtifactId id) -> const graph::Action* {
        const auto p = g.producerOf(id);
        if (!p.valid() || !graph::isThinArchive(g.action(p))) return nullptr;
        return std::ranges::all_of(g.action(p).inputs, [&](auto m) { return all.contains(m.v); }) ? &g.action(p) : nullptr;
    };
    for (const auto* list : {&a.inputs, &a.implicitInputs})
        for (auto id : *list)
            if (const auto* p = producer(id)) o += "made " + p->identity.hex() + "\n";
            else o += "in " + rel(g, g.artifact(id).path) + "\n";
    for (const auto* list : {&a.outputs, &a.implicitOutputs})
        for (auto id : *list) o += "out " + rel(g, g.artifact(id).path) + "\n";
    return o;
}

}  // namespace

Result<std::vector<std::string>> parseCacheArgs(const std::vector<std::string>& args, CachedRun& run) {
    std::size_t i = 0;
    for (; i < args.size() && args[i] != "--"; ++i) {
        const std::string& opt = args[i];
        if (opt == "--direct" || opt == "--remote-write" || opt == "--portable" || opt == "--pch" || opt == "--dwo-link") {
            (opt == "--direct"     ? run.direct
             : opt == "--portable" ? run.portable
             : opt == "--pch"      ? run.pch
             : opt == "--dwo-link" ? run.dwoLink
                                   : run.remoteWritable) = true;
            continue;
        }
        if (i + 1 >= args.size()) return diag::fail("", std::format("__cache: {} needs a value", opt));
        const std::string& v = args[++i];
        if (opt == "--key") {
            auto h = fp::Hash256::fromHex(v);
            if (!h) return diag::fail("", "__cache: bad --key");
            run.identity = *h;
        } else if (opt == "--in") run.inputs.push_back(v);
        else if (opt == "--out") run.outputs.push_back(v);
        else if (opt == "--preserve") run.preserve.push_back(v);
        else if (opt == "--depfile") run.depfile = v;
        else if (opt == "--deps") run.deps = v == "msvc" ? CachedRun::Deps::Msvc : CachedRun::Deps::Gcc;
        else if (opt == "--deps-prefix") run.depsPrefix = v;
        else if (opt == "--log") run.log = v;
        else if (opt == "--remote") run.remote = v;
        else if (opt == "--spec") {
            auto text = platform::readFile(platform::fromUtf8(v));
            if (!text) return std::unexpected(text.error());
            if (auto r = readCacheSpec(*text, run); !r) return std::unexpected(r.error());
        } else return diag::fail("", std::format("__cache: unknown option {}", opt));
    }
    if (i < args.size()) ++i;
    return std::vector<std::string>(args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
}

Result<void> readCacheSpec(std::string_view text, CachedRun& run) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto nl = text.find('\n', pos);
        std::string_view line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        pos = nl == std::string_view::npos ? text.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        const auto sp = line.find(' ');
        if (sp == std::string_view::npos) return diag::fail("", "__cache: bad spec line");
        const std::string_view k = line.substr(0, sp);
        std::string v(line.substr(sp + 1));
        if (k == "made") run.made.push_back(std::move(v));
        else if (k == "in") run.inputs.push_back(std::move(v));
        else if (k == "out") run.outputs.push_back(std::move(v));
        else if (k == "preserve") run.preserve.push_back(std::move(v));
        else return diag::fail("", "__cache: bad spec line");
    }
    return {};
}

CacheLogCounts takeCacheLog(const graph::Graph& g) {
    CacheLogCounts c;
    const fs::path p = platform::fromUtf8(g.meta().buildDir) / "cache.log";
    auto text = platform::readFile(p);
    if (!text) return c;
    std::error_code ec;
    fs::remove(p, ec);
    c.lines = *text;
    std::size_t pos = 0;
    while (pos < text->size()) {
        switch ((*text)[pos]) {
            case 'H': ++c.hits; break;
            case 'R': ++c.hits, ++c.remoteHits; break;
            case 'N': ++c.elsewhere; break;
            case 'S': ++c.stored; break;
            case 'I': ++c.stored, ++c.sameCode; break;
            case 'U': ++c.stored, ++c.uploaded; break;
            case 'E': ++c.remoteErrors; break;
            case 'M': ++c.misses; break;
            case 'F': ++c.failed; break;
            case 'V': ++c.mismatches; break;
            case 'Q': ++c.quarantined; break;
            default: break;
        }
        const auto nl = text->find('\n', pos);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return c;
}

bool responseFilesPresent(const graph::Graph& g) {
    std::vector<std::string> files;
    for (const auto& a : g.actions()) {
        if (a.cache == graph::ActionCache::Declared) files.push_back(cacheSpecPath(g, a));
        if (!a.rspPath.empty()) files.push_back(a.rspPath);
    }
    for (const auto& [path, content] : g.meta().files) files.push_back(path);
    std::atomic<bool> all{true};
    platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && all.load(std::memory_order_relaxed); ++i)
            if (!platform::statFile(platform::fromUtf8(files[i])).exists) all = false;
    });
    return all;
}

Result<EmitResult> writeBuildFiles(const graph::Graph& g, const Tools& tools) {
    // A first plan writes hundreds of small files, and each one waits for the
    // disk: several at a time.
    std::mutex failedMutex;
    std::optional<diag::Error> failed;
    platform::forEachRange(g.actions().size(), [&](std::size_t from, std::size_t to) {
        const auto check = [&](const auto& written) {
            if (written) return;
            const std::lock_guard lock(failedMutex);
            if (!failed) failed = written.error();
        };
        for (std::size_t i = from; i < to; ++i) {
            const auto& a = g.actions()[i];
            // The file name contains the content hash, so an existing file is current.
            if (const fs::path p = platform::fromUtf8(a.rspPath); !p.empty() && !platform::statFile(p).exists)
                check(platform::atomicWrite(p, toolchain::encodeRsp(a.rspContent, g.meta().rspEncoding)));
            if (a.cache == graph::ActionCache::Declared)
                check(platform::writeIfChanged(platform::fromUtf8(cacheSpecPath(g, a)), cacheSpecText(g, a)));
        }
    }, 16);
    if (failed) return std::unexpected(std::move(*failed));
    // PCH wrappers and unity sources: write-if-changed, so an unchanged file
    // keeps its mtime and does not rebuild what includes it (Doc 6 §6.6).
    for (const auto& [path, content] : g.meta().files) {
        const fs::path p = platform::fromUtf8(path);
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        if (auto w = platform::writeIfChanged(p, content); !w) return std::unexpected(w.error());
    }
    EmitResult r;
    r.buildNinja = platform::fromUtf8(g.meta().buildDir) / "build.ninja";
    auto changed = platform::writeIfChanged(r.buildNinja, emitNinja(g, tools));
    if (!changed) return std::unexpected(changed.error());
    r.changed = *changed;
    // Object directories must exist before the compiler writes into them
    // (cl.exe does not create directories; GCC does not either).
    std::set<std::string> dirs;
    for (const auto& a : g.actions()) {
        for (auto id : a.outputs) dirs.insert(fs::path(platform::fromUtf8(g.artifact(id).path)).parent_path().string());
        for (auto id : a.implicitOutputs)
            dirs.insert(fs::path(platform::fromUtf8(g.artifact(id).path)).parent_path().string());
    }
    for (const auto& d : dirs) {
        std::error_code ec;
        fs::create_directories(d, ec);
        if (ec) return diag::fail("", std::format("cannot create directory '{}': {}", d, ec.message()));
    }
    return r;
}

Result<std::string> findNinja() {
    const std::string name = kWindows ? "ninja.exe" : "ninja";
    if (auto exe = platform::executablePath()) {
        const fs::path p = exe->parent_path() / name;
        if (platform::statFile(p).exists) return platform::toUtf8(p);
        // Started through a symlink (winget's portable install links
        // wind.exe into its Links folder): look next to the real file.
        std::error_code ec;
        const fs::path real = fs::canonical(*exe, ec);
        if (!ec && real.parent_path() != exe->parent_path()) {
            const fs::path q = real.parent_path() / name;
            if (platform::statFile(q).exists) return platform::toUtf8(q);
        }
    }
    if (auto env = platform::getEnv("WINDHOVER_NINJA"); env && !env->empty()) {
        if (platform::statFile(platform::fromUtf8(*env)).exists) return *env;
    }
    if (auto p = platform::findOnPath("ninja")) return platform::toUtf8(*p);
    return diag::fail("E4001", "ninja was not found next to windhover or on PATH");
}

std::optional<platform::Environment> ninjaEnvironment(const graph::Graph& g) {
    const auto& captured = g.meta().env;
    if (g.meta().launcherEnv.empty() && captured.empty()) return std::nullopt;
    const auto same = [](std::string_view a, std::string_view b) {
        if constexpr (kWindows)  // environment names are case-insensitive there
            return std::ranges::equal(a, b, [](char x, char y) {
                return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
            });
        return a == b;
    };
    const auto ours = [&](std::string_view name) {
        return same(name.substr(0, 10), "WINDHOVER_") || same(name.substr(0, 8), "KESTREL_") || same(name.substr(0, 10), "CMAKEPLUS_");  // former names: getEnv()
    };
    platform::Environment env =
        captured.empty() ? platform::currentEnvironment() : platform::Environment(captured.begin(), captured.end());
    platform::Environment overlay(g.meta().launcherEnv.begin(), g.meta().launcherEnv.end());
    // The captured toolchain environment is a snapshot kept across runs;
    // Windhover's own settings (WINDHOVER_CACHE_DIR, ...) are read from now.
    if (!captured.empty()) {
        std::erase_if(env, [&](const platform::EnvVar& e) { return ours(e.first); });
        for (auto& e : platform::currentEnvironment())
            if (ours(e.first)) overlay.push_back(std::move(e));
    }
    for (const auto& [k, v] : overlay) {
        std::erase_if(env, [&](const platform::EnvVar& e) { return same(e.first, k); });
        env.emplace_back(k, v);
    }
    std::ranges::sort(env);
    return env;
}

void syncLauncherServer(const graph::Graph& g) {
    const auto& launcher = g.meta().compilerLauncher;
    if (launcher.empty() || platform::fromUtf8(launcher).stem() != "sccache") return;
    std::string stamp;
    for (const auto& [k, v] : g.meta().launcherEnv) stamp += k + "=" + v + "\n";
    const fs::path file = platform::fromUtf8(g.meta().buildDir) / "launcher-env.txt";
    const auto old = platform::readFile(file);
    if (old ? *old == stamp : stamp.empty()) return;
    diag::verbose("cache: sccache settings changed; restarting the sccache server");
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(launcher);
    spec.args = {"--stop-server"};
    spec.env = ninjaEnvironment(g);
    spec.captureOutput = true;  // "no server running" is fine
    spec.timeout = std::chrono::seconds(30);
    (void)platform::runProcess(spec);
    if (auto w = platform::atomicWrite(file, stamp); !w) diag::debug("{}", w.error().message);
}

namespace {

platform::ProcessSpec ninjaSpec(const graph::Graph& g, const Tools& tools) {
    platform::ProcessSpec spec = stepEnvironment(g);
    spec.exe = platform::fromUtf8(tools.ninja);
    spec.cwd = platform::fromUtf8(g.meta().root);
    spec.args = {"-f", rel(g, g.meta().buildDir + "/build.ninja")};
    return spec;
}

}  // namespace

platform::ProcessSpec stepEnvironment(const graph::Graph& g) {
    platform::ProcessSpec spec;
    // Ninja and therefore every compiler and linker run with the captured
    // toolchain environment (no per-action env wrapper process, see ADR-004).
    spec.env = ninjaEnvironment(g);
    // GCC objects compiled with a precompiled header depend on the address
    // the PCH was mapped at (debug location lists differ between runs), which
    // breaks reproducible builds and trips the cache verifier.
    if (g.meta().family == toolchain::Family::Gcc)
        spec.stableAddresses = std::ranges::any_of(g.actions(), [](const graph::Action& a) { return a.kind == graph::ActionKind::Pch; });
    return spec;
}

static platform::ProcessSpec buildSpec(const graph::Graph& g, const Tools& tools, const RunOptions& opts) {
    auto spec = ninjaSpec(g, tools);
    if (opts.jobs) spec.args.insert(spec.args.end(), {"-j", std::to_string(opts.jobs)});
    if (opts.keepGoing) spec.args.insert(spec.args.end(), {"-k", "0"});
    if (opts.verbose) spec.args.push_back("-v");
    if (opts.explain) spec.args.insert(spec.args.end(), {"-d", "explain"});
    for (const auto& out : opts.outputs) spec.args.push_back(rel(g, out));
    const auto setVariable = [&](const char* name, const std::string& value) {
        if (!spec.env) spec.env = platform::currentEnvironment();
        spec.env->emplace_back(name, value);
        std::ranges::sort(*spec.env);
    };
    if (opts.unityRetry) setVariable("WINDHOVER_UNITY_RETRY", g.meta().componentAuto ? "links" : "1");
    if (!opts.helpers.empty()) setVariable(kHelpersVariable, opts.helpers);
    diag::debug("running {} {}", tools.ninja, platform::joinCommandLine(spec.args));
    return spec;
}

std::optional<platform::GatedChild> startNinjaEarly(const graph::Graph& g, const Tools& tools, const RunOptions& opts) {
    if (!isVendoredNinja(tools)) return std::nullopt;
    auto child = platform::GatedChild::start(buildSpec(g, tools, opts), "WINDHOVER_NINJA_GATE");
    if (!child) return std::nullopt;  // runNinja starts it again and reports why
    return std::move(*child);
}

Result<int> runNinja(const graph::Graph& g, const Tools& tools, const RunOptions& opts, platform::GatedChild* early) {
    if (early) return early->finish();
    return platform::runInteractive(buildSpec(g, tools, opts));
}

std::set<std::size_t> unityCulprits(std::string_view errors, const std::vector<std::string>& members) {
    std::set<std::size_t> out;
    std::optional<std::size_t> current;  // the member named last: errors in a header follow "In file included from <member>"
    while (!errors.empty()) {
        const auto nl = errors.find('\n');
        std::string line(errors.substr(0, nl));
        errors = nl == std::string_view::npos ? std::string_view() : errors.substr(nl + 1);
        if (kWindows) std::ranges::replace(line, '\\', '/');
        const auto error = std::min({line.find(" error:"), line.find(" fatal error"), line.find(": error ")});
        std::size_t best = std::string::npos;
        for (std::size_t i = 0; i < members.size(); ++i)
            if (const auto at = line.find(members[i]); at < std::min(best, error)) {
                best = at;
                current = i;
            }
        if (error != std::string::npos && current) out.insert(*current);
    }
    return out;
}

UnityFailures takeUnityFailures(const graph::Graph& g, bool wholeChunks) {
    UnityFailures out;
    std::size_t others = 0;
    const auto membersOf = [&](const graph::Action& a) {
        std::vector<std::string> members;
        for (auto id : a.implicitInputs)
            if (g.artifact(id).kind == graph::ArtifactKind::Source) members.push_back(g.artifact(id).path);
        return members;
    };
    for (const auto& a : g.actions()) {
        if ((!a.unity && !a.projectPch && a.kind != ActionKind::Link) || a.outputs.empty()) continue;
        const fs::path file = platform::fromUtf8(g.artifact(a.outputs.front()).path + ".unity-failed");
        if (!platform::statFile(file).exists) continue;
        const auto text = platform::readFile(file);
        std::error_code ec;
        fs::remove(file, ec);
        if (!text) continue;
        if (a.projectPch) {
            diag::verbose("{} failed with a project PCH:\n{}", a.description, *text);
            if (a.kind == ActionKind::Compile) {
                out.pchSources.insert(g.artifact(a.inputs.front()).path);
                continue;
            }
            // Its users, and those of the precompiled headers that add to it.
            std::set<graph::ArtifactId> failed(a.outputs.begin(), a.outputs.end());
            failed.insert(a.implicitOutputs.begin(), a.implicitOutputs.end());
            for (auto id : g.topoOrder()) {
                const auto& c = g.action(id);
                if (!c.projectPch || std::ranges::none_of(c.implicitInputs, [&](auto i) { return failed.contains(i); })) continue;
                if (c.kind == ActionKind::Compile) out.pchSources.insert(g.artifact(c.inputs.front()).path);
                else failed.insert(c.outputs.begin(), c.outputs.end());
            }
            continue;
        }
        std::set<std::string> culprits;
        if (a.unity) {
            const auto members = membersOf(a);
            std::set<std::size_t> named;
            if (!wholeChunks) named = unityCulprits(*text, members);
            for (std::size_t i = 0; i < members.size(); ++i)
                if (named.empty() || named.contains(i)) culprits.insert(members[i]);
        } else {
            // A chunk brings symbols into the program that its members alone would
            // not: something undefined or defined twice, in the objects named.
            // With debug info, gold names the source instead.
            for (const auto& c : g.actions()) {
                if (!c.unity || c.outputs.empty()) continue;
                const auto members = membersOf(c);
                if (text->find(fs::path(platform::fromUtf8(g.artifact(c.outputs.front()).path)).filename().string()) != std::string::npos ||
                    std::ranges::any_of(members, [&](const std::string& m) { return text->find(rel(g, m)) != std::string::npos; }))
                    culprits.insert(members.begin(), members.end());
            }
            out.fromLinks |= !culprits.empty();
            out.links = true;
            out.shared |= g.artifact(a.outputs.front()).kind != graph::ArtifactKind::Executable ||
                          text->contains("referenced by DSO");  // a hidden symbol of the program (GNU ld, lld)
        }
        // Ninja stops after the first errors, but here every program may have the same one.
        if (culprits.empty() && ++others <= 5) out.otherErrors += std::format("FAILED: {}\n{}", a.description, *text);
        out.sources.merge(culprits);
    }
    if (others > 5) out.otherErrors += std::format("... and {} more failed\n", others - 5);
    return out;
}

Result<int> runNinjaTool(const graph::Graph& g, const Tools& tools, std::string_view tool,
                         const std::vector<std::string>& args) {
    auto spec = ninjaSpec(g, tools);
    spec.args.insert(spec.args.end(), {"-t", std::string(tool)});
    spec.args.insert(spec.args.end(), args.begin(), args.end());
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0 || diag::enabled(diag::Level::Verbose)) diag::write(diag::Stream::Out, r->output);
    return r->exitCode;
}

// ---------------------------------------------------------------- import libs

namespace {

std::uint16_t rd16(std::string_view d, std::size_t o) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(d[o]) | (static_cast<unsigned char>(d[o + 1]) << 8));
}

// Where the TimeDateStamp of the COFF object (or short import object, or
// /bigobj object) at d[body, body + size) is; nullopt if it is not one.
std::optional<std::size_t> coffTimestampAt(std::string_view d, std::size_t body, std::size_t size) {
    if (size < 20) return std::nullopt;
    const std::uint16_t sig1 = rd16(d, body), sig2 = rd16(d, body + 2);
    // Import object or /bigobj header: Sig1 Sig2 Version Machine TimeDateStamp ...
    if (sig1 == 0 && sig2 == 0xFFFF) return body + 8;
    // A regular COFF object: Machine NumberOfSections TimeDateStamp ...
    switch (sig1) {
        case 0x8664: case 0x014c: case 0xAA64: case 0x01c4: case 0xA641: return body + 4;
        default: return std::nullopt;
    }
}

bool zeroCoffTimestamp(std::string& d, std::size_t body, std::size_t size) {
    const auto at = coffTimestampAt(d, body, size);
    if (at) std::memset(d.data() + *at, 0, 4);
    return at.has_value();
}

// Returns the archive with timestamps zeroed, or nullopt if it is not a COFF archive.
std::optional<std::string> normalizeArchive(std::string_view in) {
    constexpr std::string_view kSig = "!<arch>\n";
    if (!in.starts_with(kSig)) return std::nullopt;
    std::string d(in);
    std::size_t pos = kSig.size();
    while (pos + 60 <= d.size()) {
        // Member header: name[16] date[12] uid[6] gid[6] mode[8] size[10] end[2]
        std::memset(d.data() + pos + 16, ' ', 12);
        std::string_view sizeField(d.data() + pos + 48, 10);
        std::size_t size = 0;
        for (char c : sizeField) {
            if (c < '0' || c > '9') break;
            size = size * 10 + static_cast<std::size_t>(c - '0');
        }
        const std::size_t body = pos + 60;
        if (body + size > d.size()) return std::nullopt;
        if (size >= 20 && !zeroCoffTimestamp(d, body, size))
            std::memset(d.data() + body + 4, 0, 4);  // other members: same header layout
        pos = body + size + (size & 1);
    }
    return d;
}

}  // namespace

bool importLibsEquivalent(std::string_view a, std::string_view b) {
    if (a == b) return true;
    if (a.size() != b.size()) return false;
    auto na = normalizeArchive(a);
    auto nb = normalizeArchive(b);
    return na && nb && *na == *nb;
}

bool outputsEquivalent(std::string_view a, std::string_view b) {
    if (a == b) return true;
    if (a.size() != b.size()) return false;
    if (a.starts_with("!<arch>\n")) return importLibsEquivalent(a, b);
    // An MSVC object built without /Brepro differs only in its header timestamp
    // when the code did not change.
    std::string na(a), nb(b);
    return zeroCoffTimestamp(na, 0, na.size()) && zeroCoffTimestamp(nb, 0, nb.size()) && na == nb;
}

bool sameCoffTimestamp(std::string_view a, std::string_view b) {
    const auto at = coffTimestampAt(a, 0, a.size()), bt = coffTimestampAt(b, 0, b.size());
    // Clang writes 0 with /Brepro: compiling again would not change that.
    return at && bt && a.substr(*at, 4) == b.substr(*bt, 4) && a.substr(*at, 4) != std::string_view("\0\0\0\0", 4);
}

Result<int> runGenerator(const std::vector<std::pair<std::string, std::string>>& outputs, bool always,
                         const std::vector<std::string>& argv) {
    if (argv.empty()) return diag::fail("", "__generate: no command given");
    std::error_code ec;
    for (const auto& [staged, final] : outputs) {
        const fs::path sp = platform::fromUtf8(staged);
        fs::remove(sp, ec);
        fs::create_directories(sp.parent_path(), ec);
        fs::create_directories(platform::fromUtf8(final).parent_path(), ec);
    }
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(argv.front());
    spec.args.assign(argv.begin() + 1, argv.end());
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    diag::write(diag::Stream::Out, r->output);
    if (r->exitCode != 0) return r->exitCode;
    int rc = 0;
    for (const auto& [staged, final] : outputs) {
        const fs::path sp = platform::fromUtf8(staged), fpath = platform::fromUtf8(final);
        if (platform::statFile(sp).exists) {
            auto now = platform::readFile(sp);
            auto old = platform::statFile(fpath).exists ? platform::readFile(fpath) : decltype(now){};
            if (!always && now && old && *now == *old) {
                fs::remove(sp, ec);  // unchanged: keep the old file and its mtime (restat)
                continue;
            }
            fs::rename(sp, fpath, ec);
            if (ec) {
                diag::write(diag::Stream::Err, std::format("error: cannot move '{}' to '{}': {}\n", staged, final, ec.message()));
                rc = 1;
            }
        } else if (platform::statFile(fpath).exists) {
            // Written directly (e.g. through ${gen_dir}): nothing to move.
        } else {
            diag::write(diag::Stream::Err,
                        std::format("error[E0606]: the generator did not produce '{}'\n", final));
            rc = 1;
        }
    }
    return rc;
}

void waitForNewSecond(const std::vector<std::string>& files) {
    using namespace std::chrono;
    constexpr std::int64_t kSecond = 1'000'000'000;
    constexpr std::int64_t kMargin = 20'000'000;  // file times use a coarser clock, up to 16 ms behind on Windows
    for (const auto& f : files) {
        const auto st = platform::statFile(platform::fromUtf8(f));
        if (!st.exists) continue;
        const auto now = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
        const auto wait = (st.mtimeNs / kSecond + 1) * kSecond + kMargin - now;
        if (wait > 0 && wait <= kSecond + 2 * kMargin) std::this_thread::sleep_for(nanoseconds(wait));  // not for a time in the future
    }
}

Result<int> runPreservingMtime(const std::vector<std::string>& files, const std::vector<std::string>& argv) {
    if (argv.empty()) return diag::fail("", "__preserve-mtime: no command given");
    struct Before {
        std::string path;
        std::string content;
        std::int64_t mtime = 0;
        bool existed = false;
    };
    std::vector<Before> before;
    for (const auto& f : files) {
        Before b;
        b.path = f;
        const auto st = platform::statFile(platform::fromUtf8(f));
        if (st.exists) {
            if (auto c = platform::readFile(platform::fromUtf8(f))) {
                b.content = std::move(*c);
                b.mtime = st.mtimeNs;
                b.existed = true;
            }
        }
        before.push_back(std::move(b));
    }
    if (kWindows) waitForNewSecond(files);
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(argv.front());
    spec.args.assign(argv.begin() + 1, argv.end());
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    diag::write(diag::Stream::Out, r->output);
    if (r->exitCode != 0) return r->exitCode;
    for (const auto& b : before) {
        if (!b.existed) continue;
        auto now = platform::readFile(platform::fromUtf8(b.path));
        if (now && outputsEquivalent(b.content, *now)) {
            if (auto s = platform::setMtime(platform::fromUtf8(b.path), b.mtime); !s)
                diag::warn("{}", s.error().message);
        }
    }
    return 0;
}

}  // namespace windhover::exec
