// `wind add <library>...`: the lines in windhover.toml and the install, with vcpkg if there is none.
#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/pkg/sources.hpp>
#include <windhover/pkg/vcpkg.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <format>

namespace windhover::cli {

namespace fs = std::filesystem;

namespace {

int fail(Session& s, std::string message, std::string help = {}) {
    diag::Error e = diag::makeError("", std::move(message));
    if (!help.empty()) e.help.push_back(std::move(help));
    s.report(e);
    return kUsage;
}

// Puts "name" at the end of the list `key` of [table], which may span several lines.
std::string addToList(const std::string& text, const std::string& table, const std::string& key, const std::string& name,
                      const std::string& eol) {
    bool inside = false;
    for (std::size_t at = 0; at < text.size();) {
        const auto nl = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, nl - at);
        const std::string t = trim(line.substr(0, line.find('#')));
        if (t.starts_with('[')) inside = t == "[" + table + "]";
        const auto equals = line.find('=');
        if (inside && equals != std::string::npos && trim(line.substr(0, equals)) == key) {
            std::size_t last = std::string::npos;  // the last character of the list so far
            char quote = 0;
            for (std::size_t i = at + equals + 1; i < text.size(); ++i) {
                const char c = text[i];
                if (quote) {
                    if (c == quote) quote = 0, last = i;
                } else if (c == '#') {
                    i = std::min(text.find('\n', i), text.size()) - 1;
                } else if (c == ']') {
                    if (last == std::string::npos) break;
                    const char* separator = text[last] == '[' ? "" : text[last] == ',' ? " " : ", ";
                    return std::string(text).insert(last + 1, std::format("{}\"{}\"", separator, name));
                } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
                    if (c == '"' || c == '\'') quote = c;
                    last = i;
                }
            }
            return text;
        }
        at = nl + 1;
    }
    return setInTable(text, table, key, std::format("{} = [\"{}\"]{}", key, name, eol));
}

// Downloads and bootstraps vcpkg into Windhover's own folder.
bool downloadVcpkg(const fs::path& dir) {
    const auto git = platform::findOnPath("git");
    if (!git) {
        diag::info("downloading vcpkg needs git; install it, or set VCPKG_ROOT to a vcpkg folder");
        return false;
    }
    const auto run = [](const fs::path& exe, std::vector<std::string> args) {
        platform::ProcessSpec spec;
        spec.exe = exe;
        spec.args = std::move(args);
        const auto rc = platform::runInteractive(spec);
        return rc && *rc == 0;
    };
    std::error_code ec;
    fs::remove_all(dir, ec);  // what an interrupted download left
    fs::create_directories(dir.parent_path(), ec);
    diag::info("downloading vcpkg, which builds the libraries, into {} (only this once)", platform::toUtf8(dir));
    if (!run(*git, {"clone", "https://github.com/microsoft/vcpkg", platform::toUtf8(dir)})) return false;
#ifdef _WIN32
    return run("cmd.exe", {"/c", platform::toUtf8(dir / "bootstrap-vcpkg.bat"), "-disableMetrics"});
#else
    return run("/bin/sh", {platform::toUtf8(dir / "bootstrap-vcpkg.sh"), "-disableMetrics"});
#endif
}

// Finds or downloads vcpkg, and checks that it has the libraries. False after reporting why not.
bool readyVcpkg(Session& s, const toolchain::PackageBuildInfo& build, const std::vector<std::string>& names) {
    const auto& m = *s.manifest;
    auto exe = pkg::locateVcpkg(m, build, s.root);
    // Visual Studio's copy has no library list of its own, so it cannot install without a baseline.
    std::error_code ec;
    const auto folder = [&] { return fs::weakly_canonical(*exe, ec).parent_path(); };  // PATH often has a link
    const bool bare = exe && !(m.vcpkg && m.vcpkg->baseline) && !platform::statFile(folder() / "ports").exists;
    if (!exe || bare) {
        if (m.vcpkg && m.vcpkg->root && m.vcpkg->root->value != "auto") {
            if (!exe) {
                s.report(exe.error());
                return false;
            }
        } else {
            const auto own = toolchain::ownVcpkgDir();
            if (!own || !downloadVcpkg(*own)) return !fail(s, "could not get vcpkg");
            exe = pkg::locateVcpkg(m, build, s.root);
            if (!exe) {
                s.report(exe.error());
                return false;
            }
        }
    }
    const fs::path ports = folder() / "ports";
    if (platform::statFile(ports).exists && !platform::statFile(s.root / "vcpkg-configuration.json").exists)
        for (const auto& name : names)
            if (!platform::statFile(ports / name).exists)
                return !fail(s, std::format("vcpkg has no library called '{}'", name), "search for its name on https://vcpkg.io");
    return true;
}

}  // namespace

int cmdAdd(Session& s, const std::vector<std::string>& libraries, const std::string& to) {
    using manifest::TargetType;
    const auto& m = *s.manifest;
    struct Library {
        std::string name;             // its key in [dependencies]
        std::string source, package;  // "conan" or "nuget", and the name there
        std::string version;
    };
    std::vector<Library> wanted;
    for (const auto& text : libraries) {
        Library l{text, {}, {}, {}};
        if (const auto colon = text.find(':'); colon != std::string::npos) l.source = text.substr(0, colon), l.name = text.substr(colon + 1);
        if (l.source == "vcpkg") l.source.clear();
        if (l.source.empty()) {
            if (l.name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos || l.name.empty() || l.name.starts_with('-'))
                return fail(s, std::format("'{}' is not a vcpkg library name", l.name), "they are lower case, such as fmt or boost-filesystem");
        } else {
            if (l.source != "conan" && l.source != "nuget")
                return fail(s, std::format("'{}' is not a place that libraries come from", l.source), "write fmt, conan:fmt or nuget:Microsoft.Web.WebView2");
            const auto slash = std::min(l.name.find('/'), l.name.size());
            l.package = l.name.substr(0, slash);
            if (slash < l.name.size()) l.version = l.name.substr(slash + 1);
            l.name = pkg::dependencyKey(l.package);
            if (l.name.empty() || l.package.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != std::string::npos ||
                l.version.find_first_of("\"\\\r\n") != std::string::npos)
                return fail(s, std::format("'{}' is not a package name", text), "write it as in conan:zlib or conan:zlib/1.3.1");
        }
        const auto old = std::ranges::find_if(m.dependencies, [&](const auto& d) { return d.name.value == l.name; });
        if (old != m.dependencies.end() && (l.source == "conan" ? !old->conan : l.source == "nuget" ? !old->nuget : !old->fromVcpkg()))
            return fail(s, std::format("windhover.toml already has '{}' from somewhere else", l.name), "remove it from [dependencies] first");
        wanted.push_back(std::move(l));
    }

    // The target that will use them.
    const auto scope = defaultTargets(s);
    std::vector<const manifest::Target*> candidates;
    std::string all;
    for (const auto& t : m.targets) {
        const bool fits = !to.empty() ? t.name.value == to
                                      : t.type.value != TargetType::Test && !(t.hostTool && t.hostTool->value) &&
                                            (scope.empty() || std::ranges::find(scope, t.name.value) != scope.end());
        if (!fits) continue;
        candidates.push_back(&t);
        all += (all.empty() ? "" : ", ") + t.name.value;
    }
    if (candidates.empty()) return fail(s, to.empty() ? "there is no target to add it to" : std::format("there is no target '{}'", to));
    if (candidates.size() > 1)
        return fail(s, "there are several targets that could use it",
                    std::format("name one, as in `wind add {} --to {}`: {}", libraries.front(), candidates.front()->name.value, all));
    const manifest::Target& target = *candidates.front();
    const fs::path rootFile = s.root / manifest::manifestName(s.root);
    const fs::path targetFile = s.root / platform::fromUtf8(target.name.loc.file);
    if (targetFile.extension() != ".toml")
        return fail(s, std::format("'{}' is made by {}", target.name.value, target.name.loc.file), "add the library to its packages there");

    auto tc = toolchain::discover(discoveryRequest(s, s.platform));
    if (!tc) {
        s.report(tc.error());
        return kUsage;
    }
    std::vector<std::string> names;
    for (const auto& l : wanted)
        if (l.source.empty()) names.push_back(l.name);
    if (!names.empty() && !readyVcpkg(s, (*tc)->packageBuildInfo(), names)) return kUsage;

    // The edited files, and what they were.
    std::map<fs::path, std::pair<std::string, std::string>> files;
    for (const auto& file : {rootFile, targetFile}) {
        auto text = platform::readFile(file);
        if (!text) return fail(s, std::format("cannot read {}", platform::toUtf8(file)));
        files.try_emplace(file, *text, *text);
    }
    const auto has = [](const manifest::StringList& list, const std::string& name) {
        return std::ranges::any_of(list, [&](const auto& r) { return manifest::parsePackageRef(r.value).port == name; });
    };
    for (auto& [name, source, package, version] : wanted) {
        std::string& root = files.at(rootFile).second;
        const std::string eol = root.contains("\r\n") ? "\r" : "";
        if (std::ranges::none_of(m.dependencies, [&](const auto& d) { return d.name.value == name; })) {
            std::string value = "\"*\"";
            if (!source.empty()) {
                if (version.empty()) {
                    auto latest = source == "conan" ? pkg::latestConan(package, s.root) : pkg::latestNuget(package);
                    if (!latest) {
                        s.report(latest.error());
                        return kUsage;
                    }
                    version = std::move(*latest);
                }
                value = std::format("{{ {} = \"{}/{}\" }}", source, package, version);
            }
            root = setInTable(root, "dependencies", name, std::format("{} = {}{}", name, value, eol));
        }
        std::string& own = files.at(targetFile).second;
        if (!has(target.packages, name) && !has(target.publicPackages, name))
            own = addToList(own, "target." + target.name.value, "packages", name, own.contains("\r\n") ? "\r" : "");
    }
    const auto restore = [&] {
        for (const auto& [file, text] : files)
            if (auto w = platform::writeIfChanged(file, text.first); !w) s.report(w.error());
        diag::info("windhover.toml is as it was");
        return kBuildFailed;
    };
    for (const auto& [file, text] : files)
        if (auto w = platform::writeIfChanged(file, text.second); !w) {
            s.report(w.error());
            return restore();
        }

    Session next;
    next.global = s.global;
    next.platform = s.platform;
    if (!loadProject(next) || !resolveDependencies(next, **tc, false)) return restore();
    std::string list;
    for (const auto& l : wanted) list += (list.empty() ? "" : ", ") + l.name;
    diag::write(diag::Stream::Out, std::format("added {} to '{}'; include its headers and run `wind build`\n", list, target.name.value));
    return kOk;
}

}  // namespace windhover::cli
