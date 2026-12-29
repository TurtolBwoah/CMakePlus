// The resolve phase for packages (Doc 9 §9.4, §9.6) and `wind deps`.
#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/model/model.hpp>
#include <windhover/pkg/pkgconfig.hpp>
#include <windhover/pkg/sources.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <format>

namespace windhover::cli {

namespace fs = std::filesystem;

namespace {

// All configs share one vcpkg triplet, so they must agree on the CRT kind.
std::optional<manifest::Linkage> crtLinkage(Session& s) {
    std::optional<manifest::Linkage> crt;
    std::string first;
    for (const auto& name : model::configNames(*s.manifest)) {
        auto cfg = model::resolveConfig(*s.manifest, name);
        if (!cfg) {
            s.report(cfg.error());
            return std::nullopt;
        }
        const auto k = cfg->runtime == manifest::Runtime::Static || cfg->runtime == manifest::Runtime::StaticDebug
                           ? manifest::Linkage::Static
                           : manifest::Linkage::Dynamic;
        if (crt && *crt != k) {
            auto e = diag::makeError("E0704", std::format("configs '{}' and '{}' use different runtime kinds (static and "
                                                          "dynamic); vcpkg dependencies are installed for one",
                                                          first, name));
            e.withHelp("use runtime = \"dynamic\"/\"dynamic-debug\" in every config, or \"static\"/\"static-debug\" "
                       "in every config");
            s.report(e);
            return std::nullopt;
        }
        if (!crt) first = name;
        crt = k;
    }
    return crt;
}

manifest::CfgContext cfgContext(const toolchain::Toolchain& tc) {
    const auto platform = tc.platform();
    manifest::CfgContext ctx;
    ctx.os = platform.os;
    ctx.arch = platform.arch;
    return ctx;
}

}  // namespace

static std::optional<pkg::PackageSet> resolveVcpkg(Session& s, const toolchain::Toolchain& tc, bool force) {
    const auto& m = *s.manifest;
    const auto ctx = cfgContext(tc);
    if (std::ranges::none_of(m.dependencies, [&](const auto& d) {
            return d.fromVcpkg() && (!d.platform || manifest::evalCfg(*d.platform, ctx));
        }))
        return pkg::PackageSet{};
    const auto crt = crtLinkage(s);
    if (!crt) return std::nullopt;

    pkg::InstallRequest req;
    req.root = s.root;
    req.manifest = &m;
    req.tool = tc.packageBuildInfo();
    req.triplet.arch = req.tool.arch;
    req.triplet.system = req.tool.system;
    req.triplet.crt = *crt;
    req.triplet.library = m.vcpkg && m.vcpkg->linkage ? m.vcpkg->linkage->value : manifest::Linkage::Static;
    req.triplet.releaseOnly = m.vcpkg && m.vcpkg->releaseInDebug && m.vcpkg->releaseInDebug->value;
    req.triplet.msvcToolsetVersion = req.tool.msvcToolsetVersion;
    req.triplet.minVersion = req.tool.minVersion;
    req.triplet.simulator = req.tool.platform.simulator;
    req.verbose = diag::enabled(diag::Level::Verbose);
    req.force = force;
    const auto t0 = std::chrono::steady_clock::now();
    auto inst = pkg::ensureInstalled(req);
    if (!inst) {
        s.report(inst.error());
        return std::nullopt;
    }
    s.packagesInstalled |= inst->ran;
    if (inst->ran)
        diag::info("vcpkg: {} package(s) installed for {} ({} ms)", inst->ports.size(), inst->triplet,
                   std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    else
        diag::debug("vcpkg: dependencies unchanged, install skipped");

    auto ninja = exec::findNinja();
    if (!ninja) {
        s.report(ninja.error());
        return std::nullopt;
    }
    pkg::ProbeRequest pr;
    pr.root = s.root;
    pr.manifest = &m;
    pr.install = *inst;
    pr.tool = req.tool;
    pr.toolEnv = tc.environment();
    pr.ninja = *ninja;
    pr.refs = pkg::referencedPackages(m);
    pr.verbose = req.verbose;
    auto set = pkg::resolvePackages(pr);
    if (!set) {
        s.report(set.error());
        return std::nullopt;
    }
    return std::move(*set);
}

std::optional<pkg::PackageSet> resolveDependencies(Session& s, const toolchain::Toolchain& tc, bool force) {
    auto set = resolveVcpkg(s, tc, force);
    if (!set) return std::nullopt;
    auto system = pkg::resolvePkgConfig(*s.manifest, pkg::referencedPackages(*s.manifest), cfgContext(tc), tc.packageBuildInfo());
    if (!system) {
        s.report(system.error());
        return std::nullopt;
    }
    pkg::PackageSet own;
    own.refs = pkg::resolvePrebuilt(*s.manifest, pkg::referencedPackages(*s.manifest), cfgContext(tc), s.root);
    own.refs.insert(own.refs.end(), system->begin(), system->end());
    if (std::ranges::any_of(s.manifest->dependencies, [](const auto& d) { return d.conan || d.nuget; })) {
        const auto crt = crtLinkage(s);
        if (!crt) return std::nullopt;
        const pkg::SourceRequest req{s.root, &*s.manifest, pkg::referencedPackages(*s.manifest), cfgContext(tc),
                                     tc.packageBuildInfo(), *crt, force, diag::enabled(diag::Level::Verbose)};
        for (const auto& [name, resolve] : {std::pair{"conan", &pkg::resolveConan}, std::pair{"nuget", &pkg::resolveNuget}}) {
            const auto t0 = std::chrono::steady_clock::now();
            auto found = resolve(req);
            if (!found) {
                s.report(found.error());
                return std::nullopt;
            }
            s.packagesInstalled |= found->ran;
            if (found->ran)
                diag::info("{}: packages installed ({} ms)", name,
                           std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
            own.refs.insert(own.refs.end(), found->refs.begin(), found->refs.end());
        }
    }
    if (own.refs.empty()) return set;
    fp::Hasher h;
    h.field("vcpkg", set->key);
    h.field("own", pkg::serialize(own));
    set->key = h.finish();
    set->refs.insert(set->refs.end(), own.refs.begin(), own.refs.end());
    std::ranges::sort(set->refs, {}, &pkg::ResolvedRef::ref);
    return set;
}

int cmdDeps(Session& s, const std::string& action) {
    auto tc = toolchain::discover(discoveryRequest(s, s.platform));
    if (!tc) {
        s.report(tc.error());
        return kUsage;
    }
    if (s.manifest->dependencies.empty()) {
        diag::info("no [dependencies] in {}", s.manifest->path);
        return kOk;
    }
    auto set = resolveDependencies(s, **tc, action == "install");
    if (!set) return kBuildFailed;
    if (action == "install") return kOk;
    // show
    std::string out;
    for (const auto& r : set->refs) {
        out += std::format("{} (port {}, via {})\n", r.ref, r.port, r.how);
        if (!r.cmakeTargets.empty()) {
            std::string t;
            for (const auto& x : r.cmakeTargets) t += (t.empty() ? "" : " ") + x;
            out += std::format("  targets:  {}\n", t);
        }
        for (const auto& [name, u] : {std::pair{"debug", &r.debug}, std::pair{"release", &r.release}}) {
            out += std::format("  {}:\n", name);
            for (const auto& i : u->includes) out += std::format("    include  {}\n", i);
            for (const auto& d : u->defines) out += std::format("    define   {}\n", d);
            for (const auto& c : u->compileOptions) out += std::format("    option   {}\n", c);
            for (const auto& l : u->linkItems) out += std::format("    link     {}\n", l);
            for (const auto& d : u->runtimeDlls) out += std::format("    dll      {}\n", d);
        }
    }
    diag::write(diag::Stream::Out, out);
    return kOk;
}

}  // namespace windhover::cli
