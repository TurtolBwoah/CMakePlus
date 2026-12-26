// The resolve phase for packages (Doc 9 §9.4, §9.6) and `cmakeplus deps`.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/pkg/pkgconfig.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <format>

namespace cmakeplus::cli {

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
    const auto tool = tc.packageBuildInfo();
    manifest::CfgContext ctx;
    ctx.os = tool.system == "osx" ? "macos" : tool.system;
    ctx.arch = tool.arch == "arm64" ? "aarch64" : "x86_64";
    return ctx;
}

}  // namespace

static std::optional<pkg::PackageSet> resolveVcpkg(Session& s, const toolchain::Toolchain& tc, bool force) {
    const auto& m = *s.manifest;
    const auto ctx = cfgContext(tc);
    if (std::ranges::none_of(m.dependencies, [&](const auto& d) {
            return d.pkgConfig.empty() && (!d.platform || manifest::evalCfg(*d.platform, ctx));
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
    auto system = pkg::resolvePkgConfig(*s.manifest, pkg::referencedPackages(*s.manifest), cfgContext(tc));
    if (!system) {
        s.report(system.error());
        return std::nullopt;
    }
    if (system->empty()) return set;
    pkg::PackageSet own;
    own.refs = std::move(*system);
    fp::Hasher h;
    h.field("vcpkg", set->key);
    h.field("pkg-config", pkg::serialize(own));
    set->key = h.finish();
    set->refs.insert(set->refs.end(), own.refs.begin(), own.refs.end());
    std::ranges::sort(set->refs, {}, &pkg::ResolvedRef::ref);
    return set;
}

int cmdDeps(Session& s, const std::string& action) {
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

}  // namespace cmakeplus::cli
