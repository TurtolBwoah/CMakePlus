// Conan packages: one `conan install` for debug and one for release, read back from its JSON output.
#include <windhover/pkg/sources.hpp>

#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace windhover::pkg {

namespace fs = std::filesystem;

namespace {

std::string withoutRevision(std::string_view ref) { return std::string(ref.substr(0, ref.find('#'))); }

const manifest::Dependency* dependencyOf(const manifest::Manifest& m, const std::string& port) {
    const auto dep = std::ranges::find_if(m.dependencies, [&](const auto& d) { return d.name.value == port; });
    return dep == m.dependencies.end() ? nullptr : &*dep;
}

diag::Result<fs::path> findConan() {
    if (auto p = platform::findOnPath("conan")) return *p;
    auto e = diag::makeError("E3117", "conan was not found on PATH");
    e.withHelp("install it with `pipx install conan` (or `pip install conan`), or see https://conan.io/downloads");
    return std::unexpected(std::move(e));
}

fs::path defaultProfile() {
    fs::path home;
    if (auto h = platform::getEnv("CONAN_HOME"); h && !h->empty()) home = platform::fromUtf8(*h);
    else if (auto u = platform::getEnv("HOME"); u && !u->empty()) home = platform::fromUtf8(*u) / ".conan2";
    else if (auto w = platform::getEnv("USERPROFILE"); w && !w->empty()) home = platform::fromUtf8(*w) / ".conan2";
    const auto name = platform::getEnv("CONAN_DEFAULT_PROFILE");
    return home / "profiles" / platform::fromUtf8(name && !name->empty() ? *name : "default");
}

// Runs conan, which writes JSON to `out`.
diag::Result<json::Value> runConan(const fs::path& conan, std::vector<std::string> args, const fs::path& out, bool verbose) {
    platform::ProcessSpec spec;
    spec.exe = conan;
    spec.captureOutput = true;
    if (!platform::statFile(defaultProfile()).exists) {  // Conan's guess of this machine's compiler
        spec.args = {"profile", "detect", "--exist-ok"};
        if (auto r = platform::runProcess(spec); !r) return std::unexpected(r.error());
    }
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    fs::remove(out, ec);
    spec.args = std::move(args);
    for (const char* a : {"--format=json", "--out-file"}) spec.args.emplace_back(a);
    spec.args.push_back(platform::toUtf8(out));
    std::string output;
    int exitCode = 0;
    if (verbose) {
        auto r = platform::runInteractive(spec);
        if (!r) return std::unexpected(r.error());
        exitCode = *r;
    } else {
        auto r = platform::runProcess(spec);
        if (!r) return std::unexpected(r.error());
        exitCode = r->exitCode;
        output = std::move(r->output);
    }
    auto text = platform::readFile(out);
    if (exitCode != 0 || !text) {
        auto e = diag::makeError("E3118", "conan failed");
        if (const auto at = output.find("ERROR: "); at != std::string::npos) output = output.substr(at);
        if (output.size() > 4000) output = "..." + output.substr(output.size() - 4000);
        if (!output.empty()) e.withNote(output);
        e.withHelp("Windhover needs Conan 2; `wind -v deps install` shows all that Conan prints");
        return std::unexpected(std::move(e));
    }
    return json::parse(*text);
}

// The profile for MSVC: the same toolset and C runtime as the project's. Elsewhere the user's default profile serves.
std::string msvcProfile(const SourceRequest& req) {
    const auto& v = req.tool.msvcToolsetVersion;  // "14.44" -> 194
    const auto dot = v.find('.');
    return std::format("[settings]\nos=Windows\narch={}\ncompiler=msvc\ncompiler.version=19{}\ncompiler.runtime={}\n",
                       req.tool.arch == "x64" ? "x86_64" : req.tool.arch == "arm64" ? "armv8" : req.tool.arch,
                       dot == std::string::npos ? "4" : v.substr(dot + 1, 1),
                       req.crt == manifest::Linkage::Static ? "static" : "dynamic");
}

// Every folder and library that a stored result names still exists: Conan's cache can be emptied.
bool stillThere(const PackageSet& set) {
    for (const auto& r : set.refs)
        for (const auto* u : {&r.debug, &r.release}) {
            for (const auto& i : u->includes)
                if (!platform::statFile(platform::fromUtf8(i)).exists) return false;
            for (const auto& l : u->linkItems)
                if (const auto p = platform::fromUtf8(l); p.is_absolute() && p.has_extension() && !platform::statFile(p).exists) return false;
        }
    return true;
}

// "ZLIB" of the CMake target "ZLIB::ZLIB" that a component stands for.
std::string_view targetName(const json::Value& component) {
    const auto* properties = component.get("properties");
    const std::string_view target = properties ? properties->str("cmake_target_name") : "";
    return target.contains("::") ? target.substr(target.rfind(':') + 1) : "";
}

void addOnce(std::vector<std::string>& list, std::string item) {
    if (!std::ranges::contains(list, item)) list.push_back(std::move(item));
}

// Collects the components that a package needs. Static libraries have to follow what uses them, so `order` is
// filled from the end of each chain and read backwards.
struct Walk {
    const json::Value& nodes;
    std::set<std::pair<std::string, std::string>> seen{};
    std::vector<std::pair<const json::Value*, const json::Value*>> order{};  // package, component

    const json::Value* node(std::string_view name) const {
        for (const auto& [id, n] : nodes.object)
            if (n.str("name") == name && n.str("context") == "host") return &n;
        return nullptr;
    }
    void package(const json::Value& n) {
        const auto* info = n.get("cpp_info");
        if (!info) return;
        bool components = false;
        for (const auto& [name, c] : info->object)
            if (name != "root") components = true, component(n, name);
        if (!components) component(n, "root");
    }
    void component(const json::Value& n, const std::string& name) {
        const auto* info = n.get("cpp_info");
        const auto* c = info ? info->get(name) : nullptr;
        if (!c || !seen.emplace(std::string(n.str("name")), name).second) return;
        const auto* needs = c->get("requires");
        if (needs && !needs->items().empty()) {
            for (const auto& r : needs->items()) {
                const auto sep = r.string.find("::");
                if (sep == std::string::npos) {
                    component(n, r.string);
                    continue;
                }
                const auto* other = node(r.string.substr(0, sep));
                if (!other) continue;
                const std::string part = r.string.substr(sep + 2);
                const auto* theirs = other->get("cpp_info");
                if (part != "root" && theirs && theirs->get(part)) component(*other, part);
                else package(*other);  // "fmt::fmt" is the whole package
            }
        } else if (name == "root") {
            if (const auto* deps = n.get("dependencies"))
                for (const auto& [id, d] : deps->object)
                    if (flag(d, "direct") && !flag(d, "build") && !flag(d, "test"))
                        if (const auto* other = nodes.get(id)) package(*other);
        }
        order.emplace_back(&n, c);
    }
    static bool flag(const json::Value& v, std::string_view key) {
        const auto* f = v.get(key);
        return f && f->boolean;
    }
};

}  // namespace

std::string dependencyKey(std::string_view package) {
    std::string key;
    for (char c : package) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        const bool plain = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (plain) key += c;
        else if (!key.empty() && key.back() != '-') key += '-';
    }
    if (key.ends_with('-')) key.pop_back();
    return key;
}

diag::Result<PackageUsage> conanUsage(const json::Value& install, std::string_view package, std::string_view component, bool msvc) {
    const auto* graph = install.get("graph");
    const auto* nodes = graph ? graph->get("nodes") : nullptr;
    if (!nodes) return diag::fail("E3118", "conan's output has no dependency graph");
    Walk walk{*nodes};
    const auto* start = walk.node(package);
    if (!start) return diag::fail("E3118", std::format("conan's output does not name the package '{}'", package));
    if (component.empty()) {
        walk.package(*start);
    } else {
        std::string available;
        if (const auto* info = start->get("cpp_info"))
            for (const auto& [name, c] : info->object) {
                if (name == "root") continue;
                if (name == component || targetName(c) == component) {
                    walk.component(*start, name);
                    break;
                }
                available += (available.empty() ? "" : ", ") + name;
            }
        // "zlib::zlib" and "zlib::ZLIB" are the whole package.
        const auto* info = start->get("cpp_info");
        const auto* whole = info ? info->get("root") : nullptr;
        if (walk.order.empty() && (component == package || (whole && targetName(*whole) == component))) walk.package(*start);
        if (walk.order.empty())
            return diag::fail("E3110", std::format("conan package '{}' has no component '{}'; available: {}", package, component,
                                                   available.empty() ? "(none)" : available));
    }

    // What the project sees of each package: a shared library can hide the static ones inside it.
    const auto* root = nodes->get("0");
    const auto* visible = root ? root->get("dependencies") : nullptr;
    PackageUsage u;
    for (auto it = walk.order.rbegin(); it != walk.order.rend(); ++it) {
        const auto& [n, c] = *it;
        const auto strings = [&](std::string_view key) {
            std::vector<std::string> out;
            if (const auto* v = c->get(key))
                for (const auto& s : v->items()) out.push_back(s.string);
            return out;
        };
        const auto* traits = visible ? visible->get(n->str("id")) : nullptr;
        const auto libDirs = strings("libdirs");
        const bool shared = n->str("package_type") == "shared-library";
        if (shared) {
            if (msvc) {
                std::error_code ec;
                for (const auto& dir : strings("bindirs"))
                    for (const auto& f : fs::directory_iterator(platform::fromUtf8(dir), ec))
                        if (f.path().extension() == ".dll") addOnce(u.runtimeDlls, platform::toUtf8(f.path()));
            } else {
                for (const auto& dir : libDirs) addOnce(u.linkItems, "-Wl,-rpath," + dir);
            }
        }
        if (traits && Walk::flag(*traits, "headers")) {
            for (auto& i : strings("includedirs"))
                if (platform::statFile(platform::fromUtf8(i)).exists) addOnce(u.includes, std::move(i));
            for (auto& d : strings("defines")) addOnce(u.defines, std::move(d));
            for (auto& f : strings("cxxflags")) addOnce(u.compileOptions, std::move(f));
        }
        if (!traits || !Walk::flag(*traits, "libs")) continue;
        for (const auto& lib : strings("libs")) {
            std::string found;
            for (const auto& dir : libDirs)
                for (const auto& file : msvc ? std::vector{lib + ".lib", "lib" + lib + ".lib", lib}
                                             : std::vector{"lib" + lib + ".a", "lib" + lib + ".so", "lib" + lib + ".dylib", lib})
                    if (const auto p = platform::fromUtf8(dir) / platform::fromUtf8(file); found.empty() && platform::statFile(p).exists)
                        found = platform::toUtf8(p);
            if (found.empty())
                return diag::fail("E3118", std::format("conan package '{}' names the library '{}', which is not in its folders",
                                                       n->str("name"), lib));
            u.linkItems.push_back(std::move(found));
        }
        for (const char* key : {"sharedlinkflags", "exelinkflags"})
            for (auto& f : strings(key)) addOnce(u.linkItems, std::move(f));
        for (const auto& f : strings("frameworks")) u.linkItems.insert(u.linkItems.end(), {"-framework", f});
        for (const auto& lib : strings("system_libs"))
            u.linkItems.push_back(!msvc ? "-l" + lib : lib.ends_with(".lib") ? lib : lib + ".lib");
    }
    return u;
}

diag::Result<std::string> latestConan(const std::string& name, const fs::path& root) {
    auto conan = findConan();
    if (!conan) return std::unexpected(conan.error());
    auto info = runConan(*conan, {"graph", "info", "--requires=" + name + "/[*]", "--update"}, root / ".windhover" / "conan" / "latest.json", false);
    if (!info) return std::unexpected(info.error());
    if (const auto* graph = info->get("graph"))
        if (const auto* nodes = graph->get("nodes"))
            for (const auto& [id, n] : nodes->object)
                if (n.str("name") == name) return withoutRevision(n.str("ref")).substr(name.size() + 1);
    return diag::fail("E3118", std::format("conan did not say which version of '{}' is the newest", name));
}

diag::Result<SourceResult> resolveConan(const SourceRequest& req) {
    const manifest::Manifest& m = *req.manifest;
    SourceResult res;
    std::string needs, options;
    const manifest::Dependency* first = nullptr;
    for (const auto& d : m.dependencies) {
        if (!d.conan || (d.platform && !manifest::evalCfg(*d.platform, req.ctx))) continue;
        if (!first) first = &d;
        needs += d.conan->value + "\n";
        const std::string name = d.conan->value.substr(0, d.conan->value.find('/'));
        for (const auto& o : d.options) options += (o.value.contains(':') ? "" : name + "/*:") + o.value + "\n";
    }
    if (!first) return res;
    if (!req.tool.platform.name.empty()) {
        auto e = diag::makeError("E3118", std::format("Conan libraries cannot be built for --platform {} yet", req.tool.platform.name));
        e.withLoc(first->conan->loc);
        e.withHelp("use the library from vcpkg, or give this one a `platform` condition");
        return std::unexpected(std::move(e));
    }
    auto conan = findConan();
    if (!conan) {
        auto e = conan.error();
        e.withLoc(first->conan->loc);
        return std::unexpected(std::move(e));
    }

    const bool msvc = req.tool.system == "windows";
    const fs::path dir = req.root / ".windhover" / "conan";
    const std::string conanfile = "[requires]\n" + needs + "[options]\n" + options;
    // Libraries may need more than C++17, and none of those that build with it break with C++20.
    const bool cxx20 = m.project.cxxStd && m.project.cxxStd->value >= manifest::CxxStd::Cxx20;
    const std::string profile = msvc ? msvcProfile(req) : "";
    fp::Hasher h;
    h.field("windhover-conan", std::uint64_t{1});
    h.field("conanfile", conanfile);
    h.field("profile", profile);
    h.field("default-profile", platform::readFile(defaultProfile()).value_or(""));
    h.field("cxx20", std::uint64_t{cxx20});
    h.field("conan", platform::toUtf8(*conan));
    for (const auto& r : req.refs) h.field("ref", r);
    const fs::path stored = dir / (h.finish().hexPrefix(16) + ".txt");
    if (!req.force)
        if (auto text = platform::readFile(stored))
            if (auto set = deserialize(*text); set && stillThere(*set)) {
                res.refs = std::move(set->refs);
                return res;
            }

    std::error_code ec;
    fs::create_directories(dir, ec);
    if (auto w = platform::writeIfChanged(dir / "conanfile.txt", conanfile); !w) return std::unexpected(w.error());
    if (msvc)
        if (auto w = platform::writeIfChanged(dir / "msvc.profile", profile); !w) return std::unexpected(w.error());
    std::vector<json::Value> installs;
    for (const std::string type : {"Debug", "Release"}) {
        std::vector<std::string> args{"install", platform::toUtf8(dir / "conanfile.txt"), "--build=missing",
                                      "--output-folder=" + platform::toUtf8(dir), "-s:h", "build_type=" + type,
                                      "-s:h", std::string("compiler.cppstd=") + (cxx20 ? "20" : "17")};
        if (msvc) args.insert(args.end(), {"-pr:h", platform::toUtf8(dir / "msvc.profile"), "-s:h", "compiler.runtime_type=" + type});
        auto out = runConan(*conan, std::move(args), dir / (type + ".json"), req.verbose);
        if (!out) {
            auto e = out.error();
            e.withLoc(first->conan->loc);
            return std::unexpected(std::move(e));
        }
        installs.push_back(std::move(*out));
    }
    PackageSet set;
    for (const auto& ref : req.refs) {
        const auto pr = manifest::parsePackageRef(ref);
        const auto* dep = dependencyOf(m, pr.port);
        if (!dep || !dep->conan || (dep->platform && !manifest::evalCfg(*dep->platform, req.ctx))) continue;
        ResolvedRef r;
        r.ref = ref;
        r.port = pr.port;
        r.how = "conan";
        const std::string name = dep->conan->value.substr(0, dep->conan->value.find('/'));
        for (std::size_t i = 0; i < 2; ++i) {
            auto u = conanUsage(installs[i], name, pr.target, msvc);
            if (!u) {
                auto e = u.error();
                e.withLoc(dep->conan->loc);
                return std::unexpected(std::move(e));
            }
            (i == 0 ? r.debug : r.release) = std::move(*u);
        }
        set.refs.push_back(std::move(r));
    }
    if (auto w = platform::atomicWrite(stored, serialize(set)); !w) return std::unexpected(w.error());
    res.refs = std::move(set.refs);
    res.ran = true;
    return res;
}

}  // namespace windhover::pkg
