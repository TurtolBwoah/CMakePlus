#include <cmakeplus/pkg/cps.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/pkg/json.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <system_error>

namespace cmakeplus::pkg {

namespace fs = std::filesystem;

std::vector<fs::path> cpsFiles(const fs::path& instRoot, std::string_view port, std::string_view triplet) {
    std::vector<fs::path> out;
    std::error_code ec;
    const std::string prefix = std::string(port) + "_";
    const std::string suffix = "_" + std::string(triplet) + ".list";
    for (fs::directory_iterator it(instRoot / "vcpkg" / "info", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = platform::toUtf8(it->path().filename());
        if (!name.starts_with(prefix) || !name.ends_with(suffix)) continue;
        auto text = platform::readFile(it->path());
        if (!text) continue;
        std::istringstream in(*text);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.ends_with(".cps") &&
                (line.find("/share/cps/") != std::string::npos || line.find("/lib/cps/") != std::string::npos))
                out.push_back(instRoot / platform::fromUtf8(line));
        }
    }
    std::ranges::sort(out);
    return out;
}

namespace {

diag::Result<ResolvedRef> bad(const fs::path& f, std::string_view why) {
    return diag::fail("E3120", std::format("cannot use {}: {}", platform::toUtf8(f), why));
}

std::string lower(std::string_view s) {
    std::string o(s);
    std::ranges::transform(o, o.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return o;
}

struct Package {
    fs::path file;
    std::string name;
    std::string prefix;  // '/'-separated, no trailing slash
    json::Value doc;
};

class Resolver {
public:
    Resolver(fs::path dir, bool windows) : dir_(std::move(dir)), windows_(windows) {}

    diag::Result<const Package*> load(const fs::path& file) {
        const std::string key = platform::toUtf8(file);
        if (auto it = cache_.find(key); it != cache_.end()) return it->second.get();
        auto text = platform::readFile(file);
        if (!text) return std::unexpected(text.error());
        auto doc = json::parse(*text);
        if (!doc) return std::unexpected(doc.error());
        auto p = std::make_unique<Package>();
        p->file = file;
        p->name = std::string(doc->str("name"));
        if (p->name.empty() || !doc->get("components") || !doc->get("components")->isObject())
            return diag::fail("E3120", std::format("{} has no name or components", key));
        const std::string cpsDir = fp::normalizePath(platform::toUtf8(file.parent_path()));
        if (auto cpsPath = doc->str("cps_path"); cpsPath.starts_with("@prefix@")) {
            std::string tail(cpsPath.substr(8));
            while (tail.ends_with('/')) tail.pop_back();
            std::string dir = cpsDir;
            // Remove the tail ("/lib/cps") from the file's directory to get the prefix.
            if (!tail.empty() && lower(dir).ends_with(lower(tail))) dir.resize(dir.size() - tail.size());
            p->prefix = dir;
        } else if (auto pre = doc->str("prefix"); !pre.empty()) {
            p->prefix = fp::normalizePath(std::string(pre));
        } else {
            return diag::fail("E3120", std::format("{} has neither cps_path nor prefix", key));
        }
        while (p->prefix.size() > 1 && p->prefix.ends_with('/')) p->prefix.pop_back();
        p->doc = std::move(*doc);
        const Package* raw = p.get();
        cache_.emplace(key, std::move(p));
        return raw;
    }

    // Resolves `component` of `pkg` for one configuration ("debug"/"release")
    // into `u`, then its requirements (dependents before dependencies).
    std::optional<std::string> add(const Package& pkg, const std::string& component, bool debug, PackageUsage& u,
                                   int depth) {
        if (depth > 64) return "requirement chain too deep";
        if (!visited_.insert(pkg.name + ":" + component).second) return std::nullopt;
        const json::Value* comp = pkg.doc.get("components")->get(component);
        if (!comp || !comp->isObject())
            return std::format("package '{}' has no component '{}'", pkg.name, component);
        const json::Value* cfg = pickConfig(pkg, *comp, debug);
        auto attr = [&](std::string_view key) -> const json::Value* {
            if (cfg)
                if (const json::Value* v = cfg->get(key); v && !v->isNull()) return v;
            const json::Value* v = comp->get(key);
            return v && !v->isNull() ? v : nullptr;
        };
        auto path = [&](std::string_view p) {
            std::string s(p);
            if (s.starts_with("@prefix@")) s = pkg.prefix + s.substr(8);
            else if (!fp::isAbsolutePath(s)) s = fp::joinPath(platform::toUtf8(pkg.file.parent_path()), s);
            return fp::normalizePath(s);
        };
        auto languageList = [&](const json::Value* v, std::vector<std::string>& out, bool isPath) {
            if (!v) return;
            auto take = [&](const json::Value& list) {
                for (const auto& x : list.items())
                    if (x.isString()) out.push_back(isPath ? path(x.string) : x.string);
            };
            if (v->isArray()) take(*v);
            else if (v->isObject())
                for (const char* lang : {"*", "c", "cpp"})
                    if (const auto* l = v->get(lang)) take(*l);
        };
        const std::string type(comp->str("type"));
        if (type == "symbolic") return std::nullopt;
        languageList(attr("includes"), u.includes, true);
        if (const auto* defs = attr("definitions"); defs && defs->isObject()) {
            std::map<std::string, const json::Value*> merged;  // "cpp" overrides "*"
            std::vector<std::string> order;
            for (const char* lang : {"*", "cpp"})
                if (const auto* d = defs->get(lang); d && d->isObject())
                    for (const auto& [name, value] : d->object) {
                        if (!merged.contains(name)) order.push_back(name);
                        merged[name] = &value;
                    }
            for (const auto& name : order) {
                const auto* v = merged[name];
                u.defines.push_back(v->isString() ? name + "=" + v->string : name);
            }
        }
        languageList(attr("compile_flags"), u.compileOptions, false);
        if (type == "archive" || type == "dylib") {
            const json::Value* link = attr("link_location");
            const json::Value* loc = attr("location");
            if (link && link->isString()) u.linkItems.push_back(path(link->string));
            else if (loc && loc->isString()) u.linkItems.push_back(path(loc->string));
            else return std::format("component '{}:{}' has no location", pkg.name, component);
            if (type == "dylib" && windows_ && loc && loc->isString() && link) u.runtimeDlls.push_back(path(loc->string));
        }
        if (const auto* lf = attr("link_flags")) languageList(lf, u.linkItems, false);
        if (const auto* ll = attr("link_libraries")) languageList(ll, u.linkItems, false);
        for (const char* key : {"requires", "link_requires", "compile_requires"}) {
            const auto* req = attr(key);
            if (!req) continue;
            for (const auto& r : req->items()) {
                if (!r.isString()) continue;
                PackageUsage sub;
                const auto colon = r.string.find(':');
                std::optional<std::string> err;
                if (colon == 0 || colon == std::string::npos) {
                    err = add(pkg, colon == 0 ? r.string.substr(1) : r.string, debug, sub, depth + 1);
                } else {
                    const std::string other = r.string.substr(0, colon);
                    auto op = load(dir_ / (other + ".cps"));
                    if (!op) op = load(dir_ / (lower(other) + ".cps"));
                    if (!op) return std::format("required package '{}' has no .cps file next to '{}'", other, pkg.name);
                    err = add(**op, r.string.substr(colon + 1), debug, sub, depth + 1);
                }
                if (err) return err;
                const std::string_view k(key);
                if (k != "link_requires") {
                    u.includes.insert(u.includes.end(), sub.includes.begin(), sub.includes.end());
                    u.defines.insert(u.defines.end(), sub.defines.begin(), sub.defines.end());
                    u.compileOptions.insert(u.compileOptions.end(), sub.compileOptions.begin(), sub.compileOptions.end());
                }
                if (k != "compile_requires") {
                    u.linkItems.insert(u.linkItems.end(), sub.linkItems.begin(), sub.linkItems.end());
                    u.runtimeDlls.insert(u.runtimeDlls.end(), sub.runtimeDlls.begin(), sub.runtimeDlls.end());
                }
            }
        }
        return std::nullopt;
    }

    void reset() { visited_.clear(); }

private:
    static const json::Value* pickConfig(const Package& pkg, const json::Value& comp, bool debug) {
        const json::Value* cfgs = comp.get("configurations");
        if (!cfgs || !cfgs->isObject() || cfgs->object.empty()) return nullptr;
        auto named = [&](std::string_view n) -> const json::Value* {
            for (const auto& [k, v] : cfgs->object)
                if (lower(k) == n) return &v;
            return nullptr;
        };
        if (debug)
            if (const auto* d = named("debug")) return d;
        if (const auto* r = named("release")) return r;
        // The package's preferred order, skipping debug for release use.
        for (const auto& c : pkg.doc.get("configurations") ? pkg.doc.get("configurations")->items()
                                                           : std::vector<json::Value>{})
            if (c.isString() && (debug || lower(c.string) != "debug"))
                if (const auto* v = named(lower(c.string))) return v;
        for (const auto& [k, v] : cfgs->object)
            if (debug || lower(k) != "debug") return &v;
        return nullptr;
    }

    fs::path dir_;
    bool windows_;
    std::map<std::string, std::unique_ptr<Package>> cache_;
    std::set<std::string> visited_;
};

void dedupKeepFirst(std::vector<std::string>& v) {
    std::vector<std::string> out;
    for (auto& x : v)
        if (std::ranges::find(out, x) == out.end()) out.push_back(std::move(x));
    v = std::move(out);
}

}  // namespace

diag::Result<ResolvedRef> resolveCps(const fs::path& cpsFile, const std::vector<std::string>& components, bool windows) {
    Resolver r(cpsFile.parent_path(), windows);
    auto pkg = r.load(cpsFile);
    if (!pkg) return std::unexpected(pkg.error());
    std::vector<std::string> comps = components;
    if (comps.empty())
        for (const auto& c : (*pkg)->doc.get("default_components") ? (*pkg)->doc.get("default_components")->items()
                                                                     : std::vector<json::Value>{})
            if (c.isString()) comps.push_back(c.string);
    if (comps.empty())
        for (const auto& [name, c] : (*pkg)->doc.get("components")->object)
            if (c.str("type") != "symbolic" && c.str("type") != "executable") comps.push_back(name);
    if (comps.empty()) return bad(cpsFile, "no components to consume");

    ResolvedRef ref;
    ref.how = "cps";
    for (const bool debug : {true, false}) {
        r.reset();
        PackageUsage& u = debug ? ref.debug : ref.release;
        for (const auto& c : comps)
            if (auto err = r.add(**pkg, c, debug, u, 0)) return bad(cpsFile, *err);
        dedupKeepFirst(u.includes);
        dedupKeepFirst(u.defines);
        dedupKeepFirst(u.runtimeDlls);
    }
    for (const auto& c : comps) ref.cmakeTargets.push_back((*pkg)->name + ":" + c);
    return ref;
}

}  // namespace cmakeplus::pkg
