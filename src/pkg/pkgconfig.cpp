// System libraries described by pkg-config modules: [dependencies] x = { pkg_config = [...] }.
#include <cmakeplus/pkg/pkgconfig.hpp>

#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <format>

namespace cmakeplus::pkg {

namespace {

diag::Result<std::string> runPkgConfig(const std::filesystem::path& exe, std::vector<std::string> args,
                                       const manifest::Dependency& dep) {
    platform::ProcessSpec spec;
    spec.exe = exe;
    spec.args = std::move(args);
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0) {
        auto e = diag::makeError("E3115", std::format("pkg-config cannot use the modules of [dependencies.{}]", dep.name.value));
        e.withLoc(dep.pkgConfig.front().loc);
        if (!r->output.empty()) e.withNote(r->output.substr(0, r->output.find_last_not_of("\r\n") + 1));
        e.withHelp("install the library's development package (it ships the .pc file), or add its folder to PKG_CONFIG_PATH");
        return std::unexpected(std::move(e));
    }
    return std::move(r->output);
}

}  // namespace

PackageUsage parsePkgConfig(std::string_view output) {
    PackageUsage u;
    std::string text(output);
    std::ranges::replace(text, '\n', ' ');
    std::ranges::replace(text, '\r', ' ');
    auto args = splitFragment(text);
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string& a = args[i];
        if (a.empty()) continue;
        if ((a == "-isystem" || a == "-I") && i + 1 < args.size()) u.includes.push_back(args[++i]);
        else if (a.starts_with("-I")) u.includes.push_back(a.substr(2));
        else if (a.starts_with("-D")) u.defines.push_back(a.substr(2));
        else if (a.starts_with("-l") || a.starts_with("-L") || a.starts_with("-Wl,") || a == "-pthread" || !a.starts_with("-"))
            u.linkItems.push_back(std::move(a));
        else u.compileOptions.push_back(std::move(a));
    }
    return u;
}

diag::Result<std::vector<ResolvedRef>> resolvePkgConfig(const manifest::Manifest& m, const std::vector<std::string>& refs,
                                                        const manifest::CfgContext& ctx) {
    std::vector<ResolvedRef> out;
    std::filesystem::path exe;
    for (const auto& ref : refs) {
        const auto pr = manifest::parsePackageRef(ref);
        const auto dep = std::ranges::find_if(m.dependencies, [&](const auto& d) { return d.name.value == pr.port; });
        if (dep == m.dependencies.end() || dep->pkgConfig.empty()) continue;
        if (dep->platform && !manifest::evalCfg(*dep->platform, ctx)) continue;
        if (exe.empty()) {
            for (const std::string& name : {platform::getEnv("PKG_CONFIG").value_or("pkg-config"), std::string("pkgconf")})
                if (auto p = platform::findOnPath(name); p && exe.empty()) exe = *p;
            if (exe.empty()) {
                auto e = diag::makeError("E3116", "pkg-config was not found on PATH");
                e.withLoc(dep->pkgConfig.front().loc);
                e.withHelp("install pkg-config or pkgconf, or set PKG_CONFIG to its path");
                return std::unexpected(std::move(e));
            }
        }
        const bool link = !dep->link || dep->link->value;
        std::string text;
        // Two calls: Strawberry Perl's pkg-config prints only the libraries when asked for both.
        for (const char* what : {"--cflags", "--libs"}) {
            if (!link && std::string_view(what) == "--libs") continue;
            std::vector<std::string> args{what};
            for (const auto& mod : dep->pkgConfig) args.push_back(mod.value);
            auto part = runPkgConfig(exe, std::move(args), *dep);
            if (!part) return std::unexpected(part.error());
            text += *part + "\n";
        }
        ResolvedRef r;
        r.ref = ref;
        r.port = pr.port;
        r.how = "pkg-config";
        r.debug = r.release = parsePkgConfig(text);
        out.push_back(std::move(r));
    }
    return out;
}

}  // namespace cmakeplus::pkg
