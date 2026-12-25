#include <cmakeplus/pkg/vcpkg.hpp>

#include <cmakeplus/pkg/json.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <system_error>

namespace cmakeplus::pkg {

namespace fs = std::filesystem;
using manifest::CfgExpr;
using manifest::Linkage;

// ---------------------------------------------------------------- vcpkg.json

namespace {

diag::Result<std::string> platformTerm(const CfgExpr& e, bool top) {
    auto untranslatable = [&](std::string_view why) -> diag::Result<std::string> {
        return diag::fail("E0703", std::format("cannot express '{}' as a vcpkg platform: {}", manifest::toString(e), why));
    };
    switch (e.kind) {
        case CfgExpr::Kind::Flag:
            if (e.key == "windows" || e.key == "linux") return e.key;
            if (e.key == "macos") return std::string("osx");
            if (e.key == "unix") return std::string("!windows");
            return untranslatable("only os and arch predicates are known before the build");
        case CfgExpr::Kind::Equals:
            if (e.key == "os") {
                if (e.value == "windows" || e.value == "linux") return e.value;
                if (e.value == "macos") return std::string("osx");
                return untranslatable(std::format("unknown os \"{}\"", e.value));
            }
            if (e.key == "arch") {
                if (e.value == "x86_64") return std::string("x64");
                if (e.value == "aarch64") return std::string("arm64");
                if (e.value == "x86") return std::string("x86");
                return untranslatable(std::format("unknown arch \"{}\"", e.value));
            }
            return untranslatable("only os and arch predicates are known before the build");
        case CfgExpr::Kind::Not: {
            auto inner = platformTerm(e.children.front(), false);
            if (!inner) return inner;
            const bool simple = inner->find_first_of("&| ") == std::string::npos || inner->starts_with('(');
            return std::format("!{}", simple ? *inner : "(" + *inner + ")");
        }
        case CfgExpr::Kind::All:
        case CfgExpr::Kind::Any: {
            if (e.children.empty()) return untranslatable("empty all()/any()");
            std::string out;
            for (const auto& c : e.children) {
                auto t = platformTerm(c, false);
                if (!t) return t;
                if (!out.empty()) out += e.kind == CfgExpr::Kind::All ? " & " : " | ";
                out += *t;
            }
            if (e.children.size() == 1 || top) return out;
            return "(" + out + ")";
        }
    }
    return untranslatable("unsupported expression");
}

}  // namespace

Result<std::string> toVcpkgPlatform(const CfgExpr& e) { return platformTerm(e, true); }

Result<std::string> generateVcpkgJson(const manifest::Manifest& m) {
    std::vector<const manifest::Dependency*> deps;
    for (const auto& d : m.dependencies)
        if (d.pkgConfig.empty()) deps.push_back(&d);
    std::ranges::sort(deps, {}, [](const manifest::Dependency* d) { return d->name.value; });

    std::string out = "{\n";
    out += std::format("  \"$comment\": \"{}\",\n", kGeneratedMarker);
    out += "  \"dependencies\": [";
    bool first = true;
    for (const auto* d : deps) {
        out += first ? "\n" : ",\n";
        first = false;
        std::vector<std::string> fields;
        if (d->version) fields.push_back(std::format("\"version>=\": \"{}\"", json::escape(d->version->value)));
        if (d->defaultFeatures && !d->defaultFeatures->value) fields.emplace_back("\"default-features\": false");
        if (!d->features.empty()) {
            std::vector<std::string> fs;
            for (const auto& f : d->features) fs.push_back(f.value);
            std::ranges::sort(fs);
            fs.erase(std::unique(fs.begin(), fs.end()), fs.end());
            std::string list;
            for (const auto& f : fs) list += std::format("{}\"{}\"", list.empty() ? "" : ", ", json::escape(f));
            fields.push_back(std::format("\"features\": [{}]", list));
        }
        if (d->platform) {
            auto p = toVcpkgPlatform(*d->platform);
            if (!p) {
                auto err = p.error();
                if (d->platformText) err.withLoc(d->platformText->loc);
                err.withHelp("use a cfg made of os and arch predicates, e.g. 'any(windows, linux)'");
                return std::unexpected(std::move(err));
            }
            fields.push_back(std::format("\"platform\": \"{}\"", json::escape(*p)));
        }
        if (fields.empty()) {
            out += std::format("    \"{}\"", json::escape(d->name.value));
        } else {
            out += std::format("    {{\n      \"name\": \"{}\"", json::escape(d->name.value));
            for (const auto& f : fields) out += ",\n      " + f;
            out += "\n    }";
        }
    }
    out += deps.empty() ? "]" : "\n  ]";
    if (m.vcpkg && m.vcpkg->baseline)
        out += std::format(",\n  \"builtin-baseline\": \"{}\"", m.vcpkg->baseline->value);
    out += "\n}\n";
    return out;
}

Result<void> checkUserVcpkgJson(std::string_view text, const manifest::Manifest& m) {
    auto doc = json::parse(text);
    if (!doc) {
        auto e = doc.error();
        e.withNote("while reading vcpkg.json ([vcpkg] manifest = \"user\")");
        return std::unexpected(std::move(e));
    }
    std::set<std::string, std::less<>> listed;
    for (const auto& d : doc->get("dependencies") ? doc->get("dependencies")->items() : std::vector<json::Value>{}) {
        if (d.isString()) listed.insert(d.string);
        else if (d.isObject()) listed.insert(std::string(d.str("name")));
    }
    for (const auto& d : m.dependencies) {
        if (!d.pkgConfig.empty() || listed.contains(d.name.value)) continue;
        auto e = diag::makeError("E3102", std::format("[dependencies].{} is not listed in vcpkg.json", d.name.value));
        e.withLoc(d.name.loc);
        e.withHelp(std::format("with [vcpkg] manifest = \"user\", add \"{}\" to the \"dependencies\" of vcpkg.json",
                               d.name.value));
        return std::unexpected(std::move(e));
    }
    return {};
}

// ---------------------------------------------------------------- triplets

namespace {
std::string platformToolset(std::string_view version) {
    // "14.44" -> v143 (VS 2022: 14.30-14.49), 14.2x -> v142, 14.5x -> v145.
    int minor = 0;
    if (auto dot = version.find('.'); dot != std::string_view::npos)
        for (char c : version.substr(dot + 1)) {
            if (c < '0' || c > '9') break;
            minor = minor * 10 + (c - '0');
        }
    if (minor >= 50) return "v145";
    if (minor >= 30) return "v143";
    return "v142";
}
}  // namespace

Triplet makeTriplet(const TripletSpec& s) {
    std::string c = "# generated by cmakeplus from cmakeplus.toml; do not edit (Doc 9 \xC2\xA7" "9.5)\n";
    const bool windows = s.system == "windows";
    const Linkage crt = windows ? s.crt : Linkage::Dynamic;
    c += std::format("set(VCPKG_TARGET_ARCHITECTURE {})\n", s.arch);
    c += std::format("set(VCPKG_CRT_LINKAGE {})\n", crt == Linkage::Static ? "static" : "dynamic");
    c += std::format("set(VCPKG_LIBRARY_LINKAGE {})\n", s.library == Linkage::Static ? "static" : "dynamic");
    if (s.system == "linux") c += "set(VCPKG_CMAKE_SYSTEM_NAME Linux)\n";
    if (s.system == "osx") {
        c += "set(VCPKG_CMAKE_SYSTEM_NAME Darwin)\n";
        c += std::format("set(VCPKG_OSX_ARCHITECTURES {})\n", s.arch == "arm64" ? "arm64" : "x86_64");
    }
    if (!windows && s.library == Linkage::Dynamic) c += "set(VCPKG_FIXUP_ELF_RPATH ON)\n";
    if (s.releaseOnly) c += "set(VCPKG_BUILD_TYPE release)\n";
    if (windows && !s.msvcToolsetVersion.empty()) {
        c += std::format("set(VCPKG_PLATFORM_TOOLSET {})\n", platformToolset(s.msvcToolsetVersion));
        c += std::format("set(VCPKG_PLATFORM_TOOLSET_VERSION {})\n", s.msvcToolsetVersion);
    }
    if (windows && !s.vsPath.empty()) c += std::format("set(VCPKG_VISUAL_STUDIO_PATH \"{}\")\n", s.vsPath);

    std::string name = s.arch + "-cmakeplus-";
    name += windows ? (crt == Linkage::Static ? "mt" : "md") : s.system;
    name += s.library == Linkage::Static ? "-static" : "-dynamic";
    if (s.releaseOnly) name += "-rel";
    if (windows && !s.msvcToolsetVersion.empty()) {
        std::string v = s.msvcToolsetVersion;
        std::erase(v, '.');
        name += "-msvc" + v;
    }
    name += "-" + fp::hashBytes(c).hexPrefix(8);
    return {name, c};
}

// ---------------------------------------------------------------- locating vcpkg

namespace {
#ifdef _WIN32
constexpr std::string_view kVcpkgExe = "vcpkg.exe";
#else
constexpr std::string_view kVcpkgExe = "vcpkg";
#endif

bool isFile(const fs::path& p) {
    const auto st = platform::statFile(p);
    return st.exists && !st.isDirectory;
}
}  // namespace

Result<fs::path> locateVcpkg(const manifest::Manifest& m, const toolchain::PackageBuildInfo& tool,
                             const fs::path& root) {
    if (m.vcpkg && m.vcpkg->root && m.vcpkg->root->value != "auto") {
        fs::path dir = platform::fromUtf8(m.vcpkg->root->value);
        if (dir.is_relative()) dir = root / dir;
        const fs::path exe = dir / kVcpkgExe;
        if (isFile(exe)) return exe;
        auto e = diag::makeError("E3100", std::format("vcpkg not found: [vcpkg] root = \"{}\" has no {}",
                                                      m.vcpkg->root->value, kVcpkgExe));
        e.withLoc(m.vcpkg->root->loc);
        e.withHelp(std::format("run bootstrap-vcpkg in {}, or set root = \"auto\"", platform::toUtf8(dir)));
        return std::unexpected(std::move(e));
    }
    if (auto env = platform::getEnv("VCPKG_ROOT"); env && !env->empty()) {
        const fs::path exe = platform::fromUtf8(*env) / kVcpkgExe;
        if (isFile(exe)) return exe;
    }
    if (!tool.vsInstallPath.empty()) {
        const fs::path exe = platform::fromUtf8(tool.vsInstallPath) / "VC" / "vcpkg" / kVcpkgExe;
        if (isFile(exe)) return exe;
    }
    if (auto onPath = platform::findOnPath("vcpkg")) return *onPath;
    auto e = diag::makeError("E3100", "vcpkg not found");
    e.withHelp("set VCPKG_ROOT to a bootstrapped vcpkg checkout, set [vcpkg] root, or install Visual Studio "
               "with the vcpkg component");
    return std::unexpected(std::move(e));
}

// ---------------------------------------------------------------- install

fs::path installRoot(const fs::path& root) { return root / "out" / "vcpkg_installed"; }
fs::path tripletDir(const fs::path& root) { return root / ".cmakeplus" / "triplets"; }
fs::path stampPath(const fs::path& root) { return root / ".cmakeplus" / "vcpkg.stamp"; }

namespace {

TripletSpec hostSpec(const TripletSpec& target) {
    TripletSpec h = target;
    h.library = Linkage::Static;
    h.crt = Linkage::Dynamic;
    h.releaseOnly = true;
    return h;
}

// Hashes every file below `dir` (relative path and content), sorted.
void hashTree(fp::Hasher& h, const fs::path& dir) {
    std::error_code ec;
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) files.push_back(it->path());
    std::ranges::sort(files);
    for (const auto& f : files) {
        h.field("file", platform::toUtf8(f.lexically_relative(dir)));
        if (auto bytes = platform::readFile(f)) h.field("content", *bytes);
    }
}

std::string sigText(const fs::path& p) {
    const auto st = platform::statFile(p);
    return st.exists ? std::format("{}:{}", st.size, st.mtimeNs) : "-";
}

// The files whose signatures tell that the installed tree is unchanged.
std::vector<fs::path> watchedFiles(const fs::path& instRoot, const std::string& triplet,
                                   const std::vector<std::string>& ports) {
    std::vector<fs::path> out{instRoot / "vcpkg" / "status"};
    for (const auto& p : ports) out.push_back(instRoot / triplet / "share" / p / "vcpkg_abi_info.txt");
    return out;
}

std::string stampText(const fp::Hash256& hash, const std::string& triplet, const fs::path& instRoot,
                      const std::vector<std::string>& ports) {
    std::string s = std::format("cmakeplus-vcpkg 1\nhash {}\ntriplet {}\n", hash.hex(), triplet);
    for (const auto& f : watchedFiles(instRoot, triplet, ports))
        s += std::format("F\t{}\t{}\n", platform::toUtf8(f.lexically_relative(instRoot)), sigText(f));
    return s;
}

bool stampMatches(const fs::path& stamp, const fp::Hash256& hash, const fs::path& instRoot) {
    auto text = platform::readFile(stamp);
    if (!text) return false;
    std::istringstream in(*text);
    std::string line;
    if (!std::getline(in, line) || line != "cmakeplus-vcpkg 1") return false;
    if (!std::getline(in, line) || line != "hash " + hash.hex()) return false;
    if (!std::getline(in, line) || !line.starts_with("triplet ")) return false;
    bool any = false;
    while (std::getline(in, line)) {
        if (!line.starts_with("F\t")) return false;
        const auto tab = line.find('\t', 2);
        if (tab == std::string::npos) return false;
        const fs::path f = instRoot / platform::fromUtf8(line.substr(2, tab - 2));
        if (sigText(f) != line.substr(tab + 1)) return false;
        any = true;
    }
    return any;
}

std::vector<std::string> splitLines(std::string_view s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < s.size()) {
        auto end = s.find('\n', start);
        if (end == std::string_view::npos) end = s.size();
        std::string line(s.substr(start, end - start));
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
        start = end + 1;
    }
    return out;
}

std::string tail(const std::vector<std::string>& lines, std::size_t n) {
    std::string out;
    for (std::size_t i = lines.size() > n ? lines.size() - n : 0; i < lines.size(); ++i) out += lines[i] + "\n";
    return out;
}

diag::Error installFailure(const std::string& output, const fs::path& logFile) {
    const auto lines = splitLines(output);
    std::string port;
    std::string errLog;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        if (port.empty()) {
            if (auto b = l.find("building "); b != std::string::npos && l.find(" failed with") != std::string::npos) {
                const auto start = b + 9;
                port = l.substr(start, l.find(' ', start) - start);
            }
        }
        if (errLog.empty() && l.find("-err.log") != std::string::npos) {
            auto first = l.find_first_not_of(" \t");
            errLog = l.substr(first == std::string::npos ? 0 : first);
        }
    }
    auto e = diag::makeError("E3101", port.empty() ? std::string("vcpkg install failed")
                                                   : std::format("vcpkg failed to build '{}'", port));
    std::string excerpt;
    if (!errLog.empty()) {
        if (auto text = platform::readFile(platform::fromUtf8(errLog))) {
            excerpt = tail(splitLines(*text), 30);
            e.withNote(std::format("build log: {}", errLog));
        }
    }
    if (excerpt.empty()) excerpt = tail(lines, 30);
    e.withNote("last lines:\n" + excerpt);
    e.withNote(std::format("full vcpkg output: {}", platform::toUtf8(logFile)));
    if (!port.empty())
        e.withHelp(std::format("check the port's build log above; a port that cannot build here can be "
                               "replaced with an overlay port or a manual = {{...}} entry"));
    return e;
}

}  // namespace

std::vector<std::string> installArgs(const InstallRequest& req, const std::string& triplet,
                                     const std::string& hostTriplet) {
    std::vector<std::string> a{"install",
                               "--x-manifest-root=" + platform::toUtf8(req.root),
                               "--x-install-root=" + platform::toUtf8(installRoot(req.root)),
                               "--triplet=" + triplet,
                               "--host-triplet=" + hostTriplet,
                               "--overlay-triplets=" + platform::toUtf8(tripletDir(req.root)),
                               "--clean-after-build"};
    if (req.manifest && req.manifest->vcpkg)
        for (const auto& src : req.manifest->vcpkg->binarySources) a.push_back("--binarysource=" + src.value);
    return a;
}

std::vector<std::string> installedPorts(const fs::path& instRoot, std::string_view triplet) {
    std::vector<std::string> out;
    auto text = platform::readFile(instRoot / "vcpkg" / "status");
    if (!text) return out;
    // Paragraphs of "Key: value" lines separated by blank lines (Debian-style).
    std::map<std::string, std::string> para;
    auto flush = [&] {
        if (!para.empty() && para["Architecture"] == triplet && !para.contains("Feature") &&
            para["Status"].find("install ok installed") != std::string::npos)
            out.push_back(para["Package"]);
        para.clear();
    };
    for (const auto& line : splitLines(*text)) {
        if (line.empty()) {
            flush();
            continue;
        }
        if (const auto colon = line.find(": "); colon != std::string::npos && line.front() != ' ')
            para[line.substr(0, colon)] = line.substr(colon + 2);
    }
    flush();
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Result<InstallResult> ensureInstalled(const InstallRequest& req) {
    const manifest::Manifest& m = *req.manifest;
    InstallResult res;
    const fs::path manifestFile = req.root / "vcpkg.json";
    const bool userMode = m.vcpkg && m.vcpkg->manifest && m.vcpkg->manifest->value == manifest::VcpkgManifestMode::User;

    // 1. vcpkg.json
    std::string vcpkgJson;
    if (userMode) {
        auto text = platform::readFile(manifestFile);
        if (!text) {
            auto e = diag::makeError("E3103", "[vcpkg] manifest = \"user\", but there is no vcpkg.json");
            e.withLoc(m.vcpkg->manifest->loc);
            e.withHelp("create vcpkg.json next to cmakeplus.toml, or remove manifest = \"user\" to let cmakeplus "
                       "generate it");
            return std::unexpected(std::move(e));
        }
        if (auto ok = checkUserVcpkgJson(*text, m); !ok) return std::unexpected(ok.error());
        vcpkgJson = std::move(*text);
    } else {
        auto gen = generateVcpkgJson(m);
        if (!gen) return std::unexpected(gen.error());
        vcpkgJson = std::move(*gen);
        if (auto existing = platform::readFile(manifestFile);
            existing && *existing != vcpkgJson && existing->find(kGeneratedMarker) == std::string::npos) {
            auto e = diag::makeError("E3103", "vcpkg.json exists and was not generated by cmakeplus");
            e.withHelp("set [vcpkg] manifest = \"user\" to keep your vcpkg.json, or delete it to let cmakeplus "
                       "generate it from [dependencies]");
            return std::unexpected(std::move(e));
        }
        if (auto w = platform::writeIfChanged(manifestFile, vcpkgJson); !w) return std::unexpected(w.error());
    }

    // 2. Triplets
    const Triplet target = makeTriplet(req.triplet);
    const Triplet host = makeTriplet(hostSpec(req.triplet));
    const fs::path tdir = tripletDir(req.root);
    std::error_code ec;
    fs::create_directories(tdir, ec);
    for (const auto* t : {&target, &host})
        if (auto w = platform::writeIfChanged(tdir / (t->name + ".cmake"), t->content); !w)
            return std::unexpected(w.error());
    res.triplet = target.name;
    res.installedDir = installRoot(req.root) / target.name;

    // 3. vcpkg
    auto exe = locateVcpkg(m, req.tool, req.root);
    if (!exe) return std::unexpected(exe.error());
    res.vcpkgExe = *exe;
    const auto args = installArgs(req, target.name, host.name);

    // 4. depsHash (Doc 9 §9.4)
    fp::Hasher h;
    h.field("cmakeplus-vcpkg", std::uint64_t{1});
    h.field("vcpkg.json", vcpkgJson);
    const fs::path configFile = req.root / "vcpkg-configuration.json";
    if (auto cfg = platform::readFile(configFile)) {
        h.field("vcpkg-configuration.json", *cfg);
        if (auto doc = json::parse(*cfg)) {
            for (const char* key : {"overlay-ports", "overlay-triplets"}) {
                if (const auto* list = doc->get(key))
                    for (const auto& d : list->items()) {
                        if (!d.isString()) continue;
                        fs::path dir = platform::fromUtf8(d.string);
                        if (dir.is_relative()) dir = req.root / dir;
                        h.field(key, d.string);
                        hashTree(h, dir);
                    }
            }
        }
    }
    h.field("triplet", target.content);
    h.field("host-triplet", host.content);
    h.field("vcpkg", platform::toUtf8(*exe));
    h.field("vcpkg-sig", sigText(*exe));
    for (const auto& a : args) h.field("arg", a);
    h.field("cc", req.tool.cc);
    h.field("cxx", req.tool.cxx);
    res.depsHash = h.finish();

    const fs::path instRoot = installRoot(req.root);
    if (!req.force && stampMatches(stampPath(req.root), res.depsHash, instRoot)) {
        res.ports = installedPorts(instRoot, target.name);
        return res;
    }

    // 5. Run vcpkg install
    std::error_code rmEc;
    fs::remove(stampPath(req.root), rmEc);
    platform::ProcessSpec spec;
    spec.exe = *exe;
    spec.args = args;
    spec.cwd = req.root;
    platform::Environment env = platform::currentEnvironment();
    auto setEnv = [&](std::string name, std::string value) {
        auto it = std::ranges::find_if(env, [&](const platform::EnvVar& v) { return v.first == name; });
        if (it != env.end()) it->second = std::move(value);
        else env.emplace_back(std::move(name), std::move(value));
    };
    if (req.jobs) setEnv("VCPKG_MAX_CONCURRENCY", std::to_string(req.jobs));
#ifndef _WIN32
    // vcpkg's Linux and macOS toolchains use CC/CXX: build dependencies with
    // the project's compiler (Doc 9 §9.5 toolset consistency).
    if (!req.tool.cc.empty()) setEnv("CC", req.tool.cc);
    if (!req.tool.cxx.empty()) setEnv("CXX", req.tool.cxx);
#endif
    std::ranges::sort(env);
    spec.env = std::move(env);

    const fs::path logDir = req.root / "out" / "logs";
    fs::create_directories(logDir, ec);
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const fs::path logFile = logDir / std::format("vcpkg-{:%Y%m%d-%H%M%S}.log", now);

    std::string output;
    int exitCode = 0;
    if (req.verbose) {
        auto r = platform::runInteractive(spec);
        if (!r) return std::unexpected(r.error());
        exitCode = *r;
    } else {
        spec.captureOutput = true;
        auto r = platform::runProcess(spec);
        if (!r) return std::unexpected(r.error());
        exitCode = r->exitCode;
        output = std::move(r->output);
        (void)platform::atomicWrite(logFile, output);
    }
    if (exitCode != 0) return std::unexpected(installFailure(output, logFile));

    res.ran = true;
    res.ports = installedPorts(instRoot, target.name);
    if (auto w = platform::atomicWrite(stampPath(req.root), stampText(res.depsHash, target.name, instRoot, res.ports));
        !w)
        return std::unexpected(w.error());
    return res;
}

}  // namespace cmakeplus::pkg
