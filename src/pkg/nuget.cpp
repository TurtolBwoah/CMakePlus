// NuGet's C++ packages: downloaded from nuget.org, and read by MSBuild, since their usage is in .targets files.
#include <windhover/pkg/sources.hpp>

#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/http.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <charconv>
#include <format>

namespace windhover::pkg {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kServer = "https://api.nuget.org/v3-flatcontainer/";

diag::Error failure(std::string message) { return diag::makeError("E3119", std::move(message)); }

diag::Result<std::string> download(const std::string& path, const std::string& what) {
    platform::HttpRequest r;
    r.url = std::string(kServer) + path;
    r.timeout = std::chrono::minutes(10);
    auto got = platform::HttpClient().request(r);
    if (!got) return std::unexpected(failure(std::format("could not download {}: {}", what, got.error().message)));
    if (got->status == 404) return std::unexpected(failure(std::format("nuget.org has no {}", what)));
    if (got->status != 200) return std::unexpected(failure(std::format("could not download {}: nuget.org answered {}", what, got->status)));
    return std::move(got->body);
}

struct Package {
    std::string id;       // lower case
    std::string version;  // as nugetVersion gives it
    fs::path dir;
};

// Downloads a package into Windhover's own folder, once for all projects.
diag::Result<bool> fetch(const Package& p) {
    if (platform::statFile(p.dir).exists) return false;
    const std::string what = std::format("package '{}' {}", p.id, p.version);
    auto bytes = download(std::format("{0}/{1}/{0}.{1}.nupkg", p.id, p.version), what);
    if (!bytes) return std::unexpected(bytes.error());
    fs::path partial = p.dir;
    partial += ".partial";
    std::error_code ec;
    fs::remove_all(partial, ec);
    fs::create_directories(partial, ec);
    const fs::path archive = partial / "package.zip";
    if (auto w = platform::atomicWrite(archive, *bytes); !w) return std::unexpected(w.error());
    platform::ProcessSpec spec;
    // Windows' own tar reads zip files; one from Git on PATH may not.
    if (auto root = platform::getEnv("SystemRoot")) spec.exe = platform::fromUtf8(*root) / "System32" / "tar.exe";
    spec.args = {"-xf", "package.zip"};
    spec.cwd = partial;
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0) return std::unexpected(failure(std::format("could not unpack {}", what)).withNote(r->output));
    fs::remove(archive, ec);
    fs::rename(partial, p.dir, ec);
    if (ec && !platform::statFile(p.dir).exists)
        return std::unexpected(failure(std::format("could not write {}: {}", platform::toUtf8(p.dir), ec.message())));
    return true;
}

// The file `name` in `dir`, whatever its case.
fs::path findFile(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    for (const auto& f : fs::directory_iterator(dir, ec))
        if (fp::asciiLower(platform::toUtf8(f.path().filename())) == name) return f.path();
    return {};
}

std::string attribute(std::string_view tag, std::string_view name) {
    for (const char quote : {'"', '\''}) {
        const std::string start = std::format(" {}={}", name, quote);
        if (const auto at = tag.find(start); at != std::string_view::npos) {
            const auto from = at + start.size();
            return std::string(tag.substr(from, tag.find(quote, from) - from));
        }
    }
    return {};
}

std::vector<std::string> splitList(std::string_view text) {
    std::vector<std::string> out;
    while (!text.empty()) {
        const auto end = std::min(text.find(';'), text.size());
        std::string item(text.substr(0, end));
        const auto from = item.find_first_not_of(" \t\r\n");
        if (from != std::string::npos) {
            item = item.substr(from, item.find_last_not_of(" \t\r\n") - from + 1);
            if (!std::ranges::contains(out, item)) out.push_back(std::move(item));
        }
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return out;
}

std::string xmlText(std::string_view s) {
    std::string out;
    for (const char c : s) out += c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '"' ? "&quot;" : std::string(1, c);
    return out;
}

// A project with no settings but those the packages' files look at, so that what it ends with comes from them.
std::string project(const SourceRequest& req, const std::vector<fs::path>& imports, bool debug) {
    const std::string platform = req.tool.arch == "x86" ? "Win32" : req.tool.arch == "arm64" ? "ARM64" : "x64";
    const auto& v = req.tool.msvcToolsetVersion;
    const std::string toolset = v.starts_with("14.5") ? "v145" : v.starts_with("14.2") ? "v142" : "v143";
    std::string s = std::format(
        "<Project>\n  <PropertyGroup>\n    <Configuration>{}</Configuration>\n    <Platform>{}</Platform>\n"
        "    <PlatformTarget>{}</PlatformTarget>\n    <PlatformShortName>{}</PlatformShortName>\n    <PlatformToolset>{}</PlatformToolset>\n"
        "    <ConfigurationType>Application</ConfigurationType>\n    <UseDebugLibraries>{}</UseDebugLibraries>\n    <Language>C++</Language>\n"
        "  </PropertyGroup>\n",
        debug ? "Debug" : "Release", platform, req.tool.arch, req.tool.arch, toolset, debug);
    s += std::format("  <ItemDefinitionGroup>\n    <ClCompile>\n      <RuntimeLibrary>MultiThreaded{}{}</RuntimeLibrary>\n"
                     "      <AdditionalIncludeDirectories/><PreprocessorDefinitions/><AdditionalOptions/>\n    </ClCompile>\n"
                     "    <Link><AdditionalDependencies/><AdditionalLibraryDirectories/><AdditionalOptions/></Link>\n  </ItemDefinitionGroup>\n",
                     debug ? "Debug" : "", req.crt == manifest::Linkage::Static ? "" : "DLL");
    for (const auto& i : imports) s += std::format("  <Import Project=\"{}\"/>\n", xmlText(platform::toUtf8(i)));
    return s + "  <ItemGroup>\n    <ClCompile Include=\"probe.cpp\"/>\n    <Link Include=\"probe.obj\"/>\n  </ItemGroup>\n</Project>\n";
}

}  // namespace

std::string nugetVersion(std::string_view version) {
    version = version.substr(0, version.find('+'));
    const auto dash = std::min(version.find('-'), version.size());
    std::vector<std::string> parts;
    for (std::string_view numbers = version.substr(0, dash); !numbers.empty();) {
        const auto end = std::min(numbers.find('.'), numbers.size());
        std::string_view n = numbers.substr(0, end);
        while (n.size() > 1 && n.front() == '0') n.remove_prefix(1);
        parts.emplace_back(n);
        numbers.remove_prefix(std::min(end + 1, numbers.size()));
    }
    while (parts.size() < 3) parts.emplace_back("0");
    if (parts.size() == 4 && parts.back() == "0") parts.pop_back();
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : ".") + p;
    return out + fp::asciiLower(version.substr(dash));
}

bool nugetVersionLess(std::string_view a, std::string_view b) {
    const auto numbers = [](std::string_view v) {
        std::vector<unsigned long long> out;
        for (v = v.substr(0, v.find('-')); !v.empty();) {
            const auto end = std::min(v.find('.'), v.size());
            unsigned long long n = 0;
            std::from_chars(v.data(), v.data() + end, n);
            out.push_back(n);
            v.remove_prefix(std::min(end + 1, v.size()));
        }
        out.resize(4);
        return out;
    };
    const auto x = numbers(a), y = numbers(b);
    if (x != y) return x < y;
    const auto pa = a.find('-'), pb = b.find('-');
    if (pa == std::string_view::npos || pb == std::string_view::npos) return pa != std::string_view::npos && pb == std::string_view::npos;
    return a.substr(pa) < b.substr(pb);  // shortcut: "rc.10" sorts before "rc.9", parse the parts if a package ever needs it
}

std::map<std::string, std::string> nugetDependencies(std::string_view nuspec) {
    std::map<std::string, std::string> out;
    bool wanted = true;
    for (std::size_t at = 0; (at = nuspec.find('<', at)) != std::string_view::npos;) {
        const bool comment = nuspec.substr(at).starts_with("<!--");
        const auto end = nuspec.find(comment ? "-->" : ">", at);
        if (end == std::string_view::npos) break;
        const auto tag = nuspec.substr(at, end - at);
        at = end + 1;
        if (tag.starts_with("<group ")) {
            const std::string framework = fp::asciiLower(attribute(tag, "targetFramework"));
            wanted = !tag.ends_with('/') && (framework.empty() || framework.starts_with("native"));  // the others are for .NET
        } else if (tag == "</group") {
            wanted = true;
        } else if (wanted && tag.starts_with("<dependency ")) {
            std::string version = attribute(tag, "version");  // "1.2.3", "[1.2.3]" or "[1.2.3, 2.0)"
            std::erase_if(version, [](char c) { return c == '[' || c == ']' || c == '(' || c == ')' || c == ' '; });
            version = version.substr(0, version.find(','));
            if (const auto id = fp::asciiLower(attribute(tag, "id")); !id.empty() && !version.empty()) out[id] = nugetVersion(version);
        }
        if (tag.starts_with("<group ") && tag.ends_with('/')) wanted = true;
    }
    return out;
}

diag::Result<PackageUsage> nugetUsage(std::string_view msbuildOutput) {
    auto doc = json::parse(msbuildOutput.substr(std::min(msbuildOutput.find('{'), msbuildOutput.size())));
    const auto* items = doc ? doc->get("Items") : nullptr;
    if (!items) return std::unexpected(failure("MSBuild did not print the packages' settings").withNote(std::string(msbuildOutput)));
    const auto value = [&](std::string_view item, std::string_view key) -> std::string {
        const auto* list = items->get(item);
        return list && !list->items().empty() ? std::string(list->items().front().str(key)) : "";
    };
    const auto clean = [](const std::string& path) {
        const auto p = platform::toUtf8(platform::fromUtf8(path).lexically_normal());
        return p.size() > 3 && (p.ends_with('/') || p.ends_with('\\')) ? p.substr(0, p.size() - 1) : p;
    };
    PackageUsage u;
    for (const auto& i : splitList(value("ClCompile", "AdditionalIncludeDirectories")))
        // Some packages also name folders that their tools would fill.
        if (platform::statFile(platform::fromUtf8(clean(i))).exists) u.includes.push_back(clean(i));
    u.defines = splitList(value("ClCompile", "PreprocessorDefinitions"));
    u.compileOptions = splitFragment(value("ClCompile", "AdditionalOptions"));
    std::vector<std::string> dirs;
    for (const auto& d : splitList(value("Link", "AdditionalLibraryDirectories"))) {
        dirs.push_back(clean(d));
        u.linkItems.push_back("/LIBPATH:" + dirs.back());  // for libraries that a header names with #pragma comment
    }
    for (const auto& lib : splitList(value("Link", "AdditionalDependencies"))) {
        std::string found = platform::fromUtf8(lib).is_absolute() ? clean(lib) : lib;
        for (const auto& d : dirs)
            if (const auto p = platform::fromUtf8(d) / platform::fromUtf8(lib); found == lib && platform::statFile(p).exists)
                found = platform::toUtf8(p);
        u.linkItems.push_back(std::move(found));
    }
    for (auto& o : splitFragment(value("Link", "AdditionalOptions"))) u.linkItems.push_back(std::move(o));
    for (const char* kind : {"ReferenceCopyLocalPaths", "Content", "None"})
        if (const auto* list = items->get(kind))
            for (const auto& i : list->items())
                if (const auto path = clean(std::string(i.str("Identity"))); fp::asciiLower(path).ends_with(".dll")) u.runtimeDlls.push_back(path);
    return u;
}

diag::Result<std::string> latestNuget(const std::string& id) {
    auto text = download(fp::asciiLower(id) + "/index.json", std::format("package '{}'", id));
    if (!text) return std::unexpected(text.error());
    auto doc = json::parse(*text);
    if (!doc) return std::unexpected(doc.error());
    std::string latest;
    if (const auto* versions = doc->get("versions"))
        for (const auto& v : versions->items())
            if (!v.string.contains('-') && (latest.empty() || nugetVersionLess(latest, v.string))) latest = v.string;
    if (latest.empty()) return std::unexpected(failure(std::format("'{0}' has only prereleases; name one, as in nuget:{0}/<version>", id)));
    return latest;
}

diag::Result<SourceResult> resolveNuget(const SourceRequest& req) {
    const manifest::Manifest& m = *req.manifest;
    SourceResult res;
    std::vector<const manifest::Dependency*> deps;
    for (const auto& d : m.dependencies)
        if (d.nuget && (!d.platform || manifest::evalCfg(*d.platform, req.ctx))) deps.push_back(&d);
    if (deps.empty()) return res;
    const auto located = [&](diag::Error e) {
        e.withLoc(deps.front()->nuget->loc);
        return std::unexpected(std::move(e));
    };
    if (req.tool.system != "windows" || req.tool.vsInstallPath.empty())
        return located(failure("NuGet's C++ packages work only with Visual Studio's compiler or clang-cl")
                           .withHelp("add platform = \"windows\" to use this one only on Windows, or take the library from vcpkg or Conan"));
    const auto store = toolchain::ownNugetDir();
    if (!store) return located(failure("no folder for NuGet packages: LOCALAPPDATA is not set"));

    // The newest version that anything asks for wins, until nothing new is named.
    std::map<std::string, Package> packages;
    std::map<std::string, std::map<std::string, std::string>> needs;
    std::vector<std::pair<std::string, std::string>> queue;
    for (const auto* d : deps) {
        const auto slash = d->nuget->value.find('/');
        queue.emplace_back(fp::asciiLower(d->nuget->value.substr(0, slash)), nugetVersion(d->nuget->value.substr(slash + 1)));
    }
    while (!queue.empty()) {
        const auto [id, version] = queue.back();
        queue.pop_back();
        if (const auto it = packages.find(id); it != packages.end() && !nugetVersionLess(it->second.version, version)) continue;
        const Package p{id, version, *store / id / version};
        auto ran = fetch(p);
        if (!ran) return located(ran.error());
        res.ran |= *ran;
        packages[id] = p;
        needs[id].clear();
        if (auto nuspec = platform::readFile(findFile(p.dir, id + ".nuspec"))) needs[id] = nugetDependencies(*nuspec);
        for (const auto& [other, v] : needs[id]) queue.emplace_back(other, v);
    }

    PackageSet set;
    fp::Hasher h;
    h.field("windhover-nuget", std::uint64_t{1});
    for (const auto& [id, p] : packages) h.field(id, platform::toUtf8(p.dir));
    h.field("tool", project(req, {}, true));
    for (const auto& r : req.refs) h.field("ref", r);
    for (const auto* d : deps) h.field(d->name.value, d->nuget->value);
    const fs::path dir = req.root / ".windhover" / "nuget";
    const fs::path stored = dir / (h.finish().hexPrefix(16) + ".txt");
    if (!req.force && !res.ran)
        if (auto text = platform::readFile(stored))
            if (auto known = deserialize(*text)) {
                res.refs = std::move(known->refs);
                return res;
            }

    std::error_code ec;
    fs::create_directories(dir, ec);
    for (const auto& ref : req.refs) {
        const auto pr = manifest::parsePackageRef(ref);
        const auto dep = std::ranges::find_if(deps, [&](const auto* d) { return d->name.value == pr.port; });
        if (dep == deps.end()) continue;
        const auto fail = [&](diag::Error e) {
            e.withLoc((*dep)->nuget->loc);
            return std::unexpected(std::move(e));
        };
        if (!pr.target.empty()) return fail(failure(std::format("NuGet packages have no parts: write \"{}\" without '::{}'", pr.port, pr.target)));
        // The package after what it needs.
        std::vector<std::string> order{fp::asciiLower((*dep)->nuget->value.substr(0, (*dep)->nuget->value.find('/')))};
        for (std::size_t i = 0; i < order.size(); ++i)
            for (const auto& [id, version] : needs[order[i]])
                if (!std::ranges::contains(order, id)) order.push_back(id);
        std::ranges::reverse(order);
        std::vector<fs::path> props, targets;
        for (const auto& id : order)
            for (auto& [list, extension] : {std::pair{&props, ".props"}, std::pair{&targets, ".targets"}})
                for (const auto& folder : {packages[id].dir / "build" / "native", packages[id].dir / "build"})
                    if (auto f = findFile(folder, id + extension); !f.empty()) {
                        list->push_back(std::move(f));
                        break;
                    }
        props.insert(props.end(), targets.begin(), targets.end());
        if (props.empty()) return fail(failure(std::format("'{}' has no settings for C++ projects; is it a .NET package?", (*dep)->nuget->value)));

        ResolvedRef r;
        r.ref = ref;
        r.port = pr.port;
        r.how = "nuget";
        for (const bool debug : {true, false}) {
            const fs::path file = dir / std::format("{}-{}.vcxproj", pr.port, debug ? "debug" : "release");
            if (auto w = platform::writeIfChanged(file, project(req, props, debug)); !w) return std::unexpected(w.error());
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(req.tool.vsInstallPath) / "MSBuild" / "Current" / "Bin" / "MSBuild.exe";
            spec.args = {platform::toUtf8(file), "-nologo", "-getItem:ClCompile,Link,ReferenceCopyLocalPaths,Content,None"};
            spec.captureOutput = true;
            auto out = platform::runProcess(spec);
            if (!out) return std::unexpected(out.error());
            if (out->exitCode != 0)
                return fail(failure(std::format("MSBuild could not read '{}'", (*dep)->nuget->value))
                                .withNote(out->output)
                                .withHelp("this needs Visual Studio 2022 17.8 or later"));
            auto u = nugetUsage(out->output);
            if (!u) return fail(u.error());
            (debug ? r.debug : r.release) = std::move(*u);
        }
        set.refs.push_back(std::move(r));
    }
    if (auto w = platform::atomicWrite(stored, serialize(set)); !w) return std::unexpected(w.error());
    res.refs = std::move(set.refs);
    return res;
}

}  // namespace windhover::pkg
