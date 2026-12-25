#include "catch_amalgamated.hpp"

#include <cmakeplus/model/model.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <filesystem>
#include <fstream>

using namespace cmakeplus;
namespace fs = std::filesystem;

namespace {

// A toolchain with fixed paths; the model only reads naming() from it.
std::unique_ptr<toolchain::Toolchain> fakeMsvc() {
    toolchain::MsvcInstall mi;
    mi.clPath = "cl.exe";
    mi.linkPath = "link.exe";
    mi.libPath = "lib.exe";
    return toolchain::makeMsvc(mi);
}

struct Project {
    fs::path root;
    manifest::Manifest m;
};

Project makeProject(const char* name, std::string_view toml, std::initializer_list<const char*> files) {
    Project p;
    p.root = fs::path(CMAKEPLUS_TEST_TMP) / name;
    fs::remove_all(p.root);
    fs::create_directories(p.root);
    for (const char* f : files) {
        fs::create_directories((p.root / f).parent_path());
        std::ofstream(p.root / f) << "// " << f << "\n";
    }
    diag::Diagnostics d;
    auto m = manifest::parse(toml, "cmakeplus.toml", d);
    for (const auto& e : d.items()) UNSCOPED_INFO(e.message);
    REQUIRE(m);
    m->dir = p.root;
    p.m = std::move(*m);
    return p;
}

const model::Target& target(const model::ProjectModel& pm, std::string_view name) {
    auto it = std::ranges::find_if(pm.targets, [&](const model::Target& t) { return t.name == name; });
    REQUIRE(it != pm.targets.end());
    return *it;
}

std::vector<std::string> names(const model::ProjectModel& pm, const std::vector<model::TargetId>& ids) {
    std::vector<std::string> v;
    for (auto id : ids) v.push_back(pm.targets[id.v].name);
    return v;
}

}  // namespace

TEST_CASE("configs: defaults, overrides and inheritance") {
    auto p = makeProject("cfg", R"(format = 1
[project]
name = "p"
[configs.release]
optimize = "max"
[configs.profile]
inherits = "release"
defines = ["PROFILING"]
[configs.fast]
)", {});
    CHECK(model::configNames(p.m) == std::vector<std::string>{"release", "profile", "fast", "debug"});
    auto dbg = model::resolveConfig(p.m, "debug").value();
    CHECK(dbg.optimize == manifest::Optimize::None);
    CHECK(dbg.runtime == manifest::Runtime::DynamicDebug);
    auto rel = model::resolveConfig(p.m, "release").value();
    CHECK(rel.optimize == manifest::Optimize::Max);  // overrides the built-in "speed"
    CHECK(rel.runtime == manifest::Runtime::Dynamic);
    CHECK(rel.determinism == manifest::Determinism::Strict);
    auto prof = model::resolveConfig(p.m, "profile").value();
    CHECK(prof.optimize == manifest::Optimize::Max);
    CHECK(prof.defines == std::vector<std::string>{"PROFILING"});
    auto fast = model::resolveConfig(p.m, "fast").value();
    CHECK(fast.optimize == manifest::Optimize::None);  // a new config starts from debug defaults
    auto bad = model::resolveConfig(p.m, "relese");
    REQUIRE_FALSE(bad);
    CHECK(bad.error().code == "E0107");
}

TEST_CASE("usage requirements propagate per Doc 10 §10.4") {
    auto p = makeProject("prop", R"(format = 1
[project]
name = "p"
[target.base]
type = "static"
sources = ["base/*.cpp"]
defines = ["BASE_PRIVATE"]
[target.base.public]
includes = ["base/include"]
defines = ["BASE_PUBLIC"]
link_libraries = ["ws2_32.lib"]
[target.base.interface]
defines = ["BASE_CONSUMERS"]
[target.mid]
type = "static"
sources = ["mid/*.cpp"]
deps = ["base"]
[target.mid.public]
includes = ["mid/include"]
[target.top]
type = "executable"
sources = ["top/*.cpp"]
deps = ["mid"]
)", {"base/b.cpp", "mid/m.cpp", "top/t.cpp"});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d);
    REQUIRE(pm);
    const auto& base = target(*pm, "base");
    CHECK(base.compile.defines == std::vector<std::string>{"BASE_PRIVATE", "BASE_PUBLIC"});
    const auto& mid = target(*pm, "mid");
    // mid sees base's public + interface, but not base's private define.
    CHECK(mid.compile.defines == std::vector<std::string>{"BASE_PUBLIC", "BASE_CONSUMERS"});
    const auto& top = target(*pm, "top");
    // base is a *private* dep of mid: its compile requirements stop at mid...
    CHECK(top.compile.defines.empty());
    REQUIRE(top.compile.includes.size() == 1);
    CHECK(top.compile.includes[0].path.ends_with("mid/include"));
    // ...but static libraries still need their private deps linked into the exe.
    CHECK(names(*pm, top.linkDeps) == std::vector<std::string>{"mid", "base"});
    CHECK(top.linkLibraries == std::vector<std::string>{"ws2_32.lib"});
    // Dependencies come before dependents in the model.
    CHECK(pm->targets.front().name == "base");
    CHECK(pm->targets.back().name == "top");
}

TEST_CASE("diamond: no duplicates and a stable link order") {
    auto p = makeProject("diamond", R"(format = 1
[project]
name = "p"
[target.d]
type = "static"
sources = ["d.cpp"]
[target.d.public]
includes = ["d/include"]
[target.b]
type = "static"
sources = ["b.cpp"]
public_deps = ["d"]
[target.c]
type = "static"
sources = ["c.cpp"]
public_deps = ["d"]
[target.a]
type = "executable"
sources = ["a.cpp"]
deps = ["b", "c"]
)", {"a.cpp", "b.cpp", "c.cpp", "d.cpp"});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d);
    REQUIRE(pm);
    const auto& a = target(*pm, "a");
    CHECK(names(*pm, a.linkDeps) == std::vector<std::string>{"b", "c", "d"});
    CHECK(a.compile.includes.size() == 1);
    // Idempotent: a second build of the model is identical.
    auto pm2 = model::buildModel(p.m, *tc, "debug", d);
    CHECK(names(*pm2, target(*pm2, "a").linkDeps) == names(*pm, a.linkDeps));
}

TEST_CASE("shared library: private deps are not re-linked by consumers, public ones are") {
    auto p = makeProject("shared", R"(format = 1
[project]
name = "p"
[target.priv]
type = "static"
sources = ["priv.cpp"]
[target.pub]
type = "static"
sources = ["pub.cpp"]
[target.dll]
type = "shared"
sources = ["dll.cpp"]
deps = ["priv"]
public_deps = ["pub"]
[target.app]
type = "executable"
sources = ["app.cpp"]
deps = ["dll"]
)", {"priv.cpp", "pub.cpp", "dll.cpp", "app.cpp"});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "release", d);
    REQUIRE(pm);
    CHECK(names(*pm, target(*pm, "app").linkDeps) == std::vector<std::string>{"dll", "pub"});
    CHECK(names(*pm, target(*pm, "dll").linkDeps) == std::vector<std::string>{"pub", "priv"});
    CHECK(target(*pm, "app").link.optimize == toolchain::Optimize::Speed);
}

TEST_CASE("cycles are reported in target vocabulary (E2001)") {
    auto p = makeProject("cycle", R"(format = 1
[project]
name = "p"
[target.core]
type = "static"
public_deps = ["render"]
[target.render]
type = "static"
public_deps = ["core"]
)", {});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d);
    REQUIRE_FALSE(pm);
    CHECK(pm.error().code == "E2001");
    REQUIRE(pm.error().notes.size() == 1);
    CHECK(pm.error().notes[0] == "cycle: core -> render -> core");
}

TEST_CASE("sources: globbing, exclusion, headers ignored, warnings and errors") {
    auto p = makeProject("sources", R"(format = 1
[project]
name = "p"
[target.t]
type = "executable"
sources = ["src/**/*.cpp", "src/**/*.h", "src/*.c", "none/*.cpp"]
exclude = ["src/platform/**"]
)", {"src/main.cpp", "src/util.h", "src/x.c", "src/platform/win.cpp", "src/sub/y.cpp"});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d);
    REQUIRE(pm);
    const auto& t = target(*pm, "t");
    std::vector<std::string> rel;
    for (const auto& s : t.sources) rel.push_back(s.relPath);
    CHECK(rel == std::vector<std::string>{"src/main.cpp", "src/sub/y.cpp", "src/x.c"});
    CHECK(t.sources[2].language == toolchain::Language::C);
    REQUIRE(d.items().size() == 1);
    CHECK(d.items()[0].code == "W0301");

    auto bad = makeProject("sources-bad", R"(format = 1
[project]
name = "p"
[target.t]
type = "executable"
sources = ["out/**/*.cpp", "../escape/*.cpp"]
)", {});
    diag::Diagnostics d2;
    auto pm2 = model::buildModel(bad.m, *tc, "debug", d2);
    REQUIRE_FALSE(pm2);
    REQUIRE(d2.items().size() == 2);
    CHECK(d2.items()[0].code == "E0310");
    CHECK(d2.items()[1].code == "E0311");
}

namespace {
pkg::PackageSet fakePackages() {
    pkg::PackageSet s;
    auto add = [&](std::string ref, std::string port, std::string inc, std::string def, std::string lib) {
        pkg::ResolvedRef r;
        r.ref = std::move(ref);
        r.port = std::move(port);
        r.how = "test";
        r.debug.includes = {inc};
        r.release.includes = {inc};
        r.debug.defines = {def};
        r.release.defines = {def};
        r.debug.linkItems = {"/inst/debug/lib/" + lib};
        r.release.linkItems = {"/inst/lib/" + lib};
        s.refs.push_back(std::move(r));
    };
    add("fmt", "fmt", "/inst/include", "FMT_LIB", "fmt.lib");
    add("zlib", "zlib", "/inst/include/zlib", "ZLIB_LIB", "z.lib");
    s.key = fp::hashBytes("fake");
    return s;
}

constexpr std::string_view kPkgProject = R"(format = 1
[project]
name = "p"
[dependencies]
fmt = "*"
zlib = "*"
[target.core]
type = "static"
sources = ["core/*.cpp"]
public_packages = ["fmt"]
packages = ["zlib"]
[target.app]
type = "executable"
sources = ["app/*.cpp"]
deps = ["core"]
)";
}  // namespace

TEST_CASE("packages: public usage propagates, link items follow static libraries") {
    auto p = makeProject("packages", kPkgProject, {"core/c.cpp", "app/a.cpp"});
    auto tc = fakeMsvc();
    const auto pkgs = fakePackages();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d, &pkgs);
    REQUIRE(pm);
    CHECK(pm->packagesKey == pkgs.key);
    const auto& core = target(*pm, "core");
    CHECK(core.compile.defines == std::vector<std::string>{"ZLIB_LIB", "FMT_LIB"});
    REQUIRE(core.compile.includes.size() == 2);
    CHECK(core.compile.includes[0].external);
    const auto& app = target(*pm, "app");
    // fmt is public: its compile usage reaches app; zlib is private: it does not.
    CHECK(app.compile.defines == std::vector<std::string>{"FMT_LIB"});
    REQUIRE(app.compile.includes.size() == 1);
    CHECK(app.compile.includes[0].path == "/inst/include");
    CHECK(app.compile.includes[0].external);
    // Both libraries are linked into the executable (core is static), debug variants.
    CHECK(app.linkLibraries == std::vector<std::string>{"/inst/debug/lib/fmt.lib", "/inst/debug/lib/z.lib"});

    auto rel = model::buildModel(p.m, *tc, "release", d, &pkgs);
    REQUIRE(rel);
    CHECK(target(*rel, "app").linkLibraries ==
          std::vector<std::string>{"/inst/lib/fmt.lib", "/inst/lib/z.lib"});
}

TEST_CASE("packages: unresolved references are E3114") {
    auto p = makeProject("packages-missing", kPkgProject, {"core/c.cpp", "app/a.cpp"});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d);
    REQUIRE_FALSE(pm);
    CHECK(pm.error().code == "E3114");
}

TEST_CASE("packages: release_in_debug rewrites the debug runtime, or is E0701 when explicit") {
    std::string toml(kPkgProject);
    toml.insert(toml.find("[dependencies]"), "[vcpkg]\nrelease_in_debug = true\n");
    auto p = makeProject("packages-rid", toml, {"core/c.cpp", "app/a.cpp"});
    auto tc = fakeMsvc();
    const auto pkgs = [] {
        auto s = fakePackages();
        s.releaseOnly = true;
        return s;
    }();
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d, &pkgs);
    REQUIRE(pm);
    CHECK(pm->config.runtime == manifest::Runtime::Dynamic);
    CHECK(target(*pm, "app").compile.runtime == toolchain::Runtime::Dynamic);
    CHECK(target(*pm, "app").linkLibraries.front() == "/inst/lib/fmt.lib");

    std::string explicitDbg = toml + "[configs.debug]\nruntime = \"dynamic-debug\"\n";
    auto p2 = makeProject("packages-rid2", explicitDbg, {"core/c.cpp", "app/a.cpp"});
    auto pm2 = model::buildModel(p2.m, *tc, "debug", d, &pkgs);
    REQUIRE_FALSE(pm2);
    CHECK(pm2.error().code == "E0701");
}

TEST_CASE("packages: a static library built for another runtime is E3201 before linking") {
    auto p = makeProject("packages-compat", kPkgProject, {"core/c.cpp", "app/a.cpp"});
    // A COFF archive with one object compiled /MD (release runtime).
    auto coff = [] {
        const std::string drectve = " /FAILIFMISMATCH:\"_ITERATOR_DEBUG_LEVEL=0\" /FAILIFMISMATCH:\"RuntimeLibrary=MD_DynamicRelease\" ";
        std::string o(60, '\0');
        const std::uint16_t machine = 0x8664, nsec = 1;
        std::memcpy(o.data(), &machine, 2);
        std::memcpy(o.data() + 2, &nsec, 2);
        std::memcpy(o.data() + 20, ".drectve", 8);
        const auto size = static_cast<std::uint32_t>(drectve.size()), ptr = std::uint32_t{60};
        std::memcpy(o.data() + 36, &size, 4);
        std::memcpy(o.data() + 40, &ptr, 4);
        o += drectve;
        std::string a = "!<arch>\n";
        a += std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", "o.obj/", "0", "0", "0", "644", o.size()) + o;
        if (o.size() & 1) a += '\n';
        return a;
    }();
    const fs::path lib = p.root / "inst" / "fmt.lib";
    fs::create_directories(lib.parent_path());
    std::ofstream(lib, std::ios::binary) << coff;
    auto pkgs = fakePackages();
    for (auto& r : pkgs.refs) {
        r.debug.linkItems = {lib.generic_string()};
        r.release.linkItems = {lib.generic_string()};
    }
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto dbg = model::buildModel(p.m, *tc, "debug", d, &pkgs);
    REQUIRE_FALSE(dbg);
    CHECK(dbg.error().code == "E3201");
    CHECK(dbg.error().message.find("MD_DynamicRelease") != std::string::npos);
    CHECK(dbg.error().message.find("config 'debug' uses MDd_DynamicDebug") != std::string::npos);
    CHECK(model::buildModel(p.m, *tc, "release", d, &pkgs));
}

TEST_CASE("cache: the launcher resolves relative to the root, or is E0801") {
    constexpr std::string_view kBase = R"(format = 1
[project]
name = "cached"
[target.app]
type = "executable"
sources = ["a.cpp"]
)";
    auto tc = fakeMsvc();
    {
        auto p = makeProject("cache-ok", std::string(kBase) + "[cache]\nbackend = \"sccache\"\nprogram = \"tools/sccache\"\n",
                             {"a.cpp", "tools/sccache"});
        diag::Diagnostics d;
        auto pm = model::buildModel(p.m, *tc, "debug", d);
        REQUIRE(pm);
        CHECK(pm->compilerLauncher.ends_with("/cache-ok/tools/sccache"));
    }
    {
        auto p = makeProject("cache-none", std::string(kBase) + "[cache]\nbackend = \"none\"\n", {"a.cpp"});
        diag::Diagnostics d;
        auto pm = model::buildModel(p.m, *tc, "debug", d);
        REQUIRE(pm);
        CHECK(pm->compilerLauncher.empty());
    }
    {
        auto p = makeProject("cache-missing", std::string(kBase) + "[cache]\nbackend = \"ccache\"\nprogram = \"nope/ccache\"\n",
                             {"a.cpp"});
        diag::Diagnostics d;
        auto pm = model::buildModel(p.m, *tc, "debug", d);
        REQUIRE_FALSE(pm);
        CHECK(pm.error().code == "E0801");
        REQUIRE(pm.error().loc);
        CHECK(pm.error().loc->line == 9);
    }
}

TEST_CASE("cache: remote URLs map to the launcher's environment") {
    namespace mf = cmakeplus::manifest;
    const auto settings = [](mf::CacheBackend b, std::string url) {
        mf::CacheSettings c;
        c.backend = mf::Located<mf::CacheBackend>{b, {}};
        c.remote = mf::Located<std::string>{std::move(url), {}};
        return c;
    };
    const std::filesystem::path root = std::filesystem::path("/work") / "game";
    const std::string base = (root.lexically_normal()).generic_string();
    using Env = std::vector<std::pair<std::string, std::string>>;
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Sccache, "s3://bucket/team/game/"), root, false) ==
          Env{{"SCCACHE_BASEDIRS", base},
              {"SCCACHE_BUCKET", "bucket"},
              {"SCCACHE_S3_KEY_PREFIX", "team/game"},
              {"SCCACHE_S3_RW_MODE", "READ_ONLY"}});
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Sccache, "gs://b"), root, true) ==
          Env{{"SCCACHE_BASEDIRS", base}, {"SCCACHE_GCS_BUCKET", "b"}, {"SCCACHE_GCS_RW_MODE", "READ_WRITE"}});
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Sccache, "azblob://c/p"), root, true) ==
          Env{{"SCCACHE_AZURE_BLOB_CONTAINER", "c"},
              {"SCCACHE_AZURE_KEY_PREFIX", "p"},
              {"SCCACHE_AZURE_RW_MODE", "READ_WRITE"},
              {"SCCACHE_BASEDIRS", base}});
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Sccache, "rediss://h:6380/0"), root, false) ==
          Env{{"SCCACHE_BASEDIRS", base},
              {"SCCACHE_REDIS_ENDPOINT", "rediss://h:6380/0"},
              {"SCCACHE_REDIS_RW_MODE", "READ_ONLY"}});
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Sccache, "https://dav.example/cache"), root, true) ==
          Env{{"SCCACHE_BASEDIRS", base},
              {"SCCACHE_WEBDAV_ENDPOINT", "https://dav.example/cache"},
              {"SCCACHE_WEBDAV_RW_MODE", "READ_WRITE"}});
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Ccache, "http://cache:8080/c"), root, false) ==
          Env{{"CCACHE_BASEDIR", base}, {"CCACHE_REMOTE_STORAGE", "http://cache:8080/c read-only"}});
    CHECK(model::cacheEnvironment(settings(mf::CacheBackend::Ccache, "redis://h"), root, true) ==
          Env{{"CCACHE_BASEDIR", base}, {"CCACHE_REMOTE_STORAGE", "redis://h"}});
    mf::CacheSettings local;
    local.backend = mf::Located<mf::CacheBackend>{mf::CacheBackend::Sccache, {}};
    CHECK(model::cacheEnvironment(local, root, true).empty());
    // An explicit mode wins over CI detection.
    CHECK(model::cacheRemoteWritable(mf::CacheMode::ReadWrite));
    CHECK_FALSE(model::cacheRemoteWritable(mf::CacheMode::ReadOnly));
}

TEST_CASE("pch: a missing header is E0314; pch_reuse_from needs the same flags (E0424)") {
    auto tc = fakeMsvc();
    {
        auto p = makeProject("pch-missing", R"(format = 1
[project]
name = "p"
[target.core]
type = "static"
sources = ["a.cpp"]
pch = "pch.h"
)", {"a.cpp"});
        diag::Diagnostics d;
        auto pm = model::buildModel(p.m, *tc, "debug", d);
        REQUIRE_FALSE(pm);
        CHECK(pm.error().code == "E0314");
    }
    constexpr std::string_view kReuse = R"(format = 1
[project]
name = "p"
[target.core]
type = "static"
sources = ["a.cpp"]
pch = "pch.h"
[target.app]
type = "executable"
sources = ["main.cpp"]
pch_reuse_from = "core"
)";
    {
        auto p = makeProject("pch-reuse", kReuse, {"a.cpp", "main.cpp", "pch.h"});
        diag::Diagnostics d;
        auto pm = model::buildModel(p.m, *tc, "debug", d);
        REQUIRE(pm);
        const auto& core = target(*pm, "core");
        const auto& app = target(*pm, "app");
        REQUIRE(app.pch);
        CHECK(app.pch->owner == core.id);
        CHECK(app.pch->header.ends_with("/pch-reuse/pch.h"));
    }
    {
        auto p = makeProject("pch-mismatch", std::string(kReuse) + "defines = [\"APP_ONLY\"]\n", {"a.cpp", "main.cpp", "pch.h"});
        diag::Diagnostics d;
        auto pm = model::buildModel(p.m, *tc, "debug", d);
        REQUIRE_FALSE(pm);
        CHECK(pm.error().code == "E0424");
        REQUIRE(pm.error().loc);
        CHECK(pm.error().loc->line == 11);
    }
}

TEST_CASE("unity: off by default, enabled per config with inheritance; unity_exclude marks sources") {
    auto p = makeProject("unity-cfg", R"(format = 1
[project]
name = "u"
[configs.release]
unity = { enabled = true, batch = 4 }
[configs.dist]
inherits = "release"
[target.core]
type = "static"
sources = ["*.cpp"]
unity_exclude = ["b.cpp"]
)", {"a.cpp", "b.cpp"});
    auto tc = fakeMsvc();
    diag::Diagnostics d;
    auto dbg = model::buildModel(p.m, *tc, "debug", d);
    REQUIRE(dbg);
    CHECK_FALSE(dbg->config.unity);
    auto dist = model::buildModel(p.m, *tc, "dist", d);
    REQUIRE(dist);
    CHECK(dist->config.unity);
    CHECK(dist->config.unityBatch == 4u);
    const auto& core = target(*dist, "core");
    REQUIRE(core.sources.size() == 2);
    CHECK_FALSE(core.sources[0].unityExcluded);
    CHECK(core.sources[1].unityExcluded);
}

TEST_CASE("generate: for_each makes one step per file; two steps cannot write one file (E0607)") {
    const char* kToml = R"(format = 1
[project]
name = "p"
[target.gen]
type = "executable"
host_tool = true
sources = ["gen.cpp"]
[target.app]
type = "executable"
sources = ["main.cpp"]
[[target.app.generate]]
name = "data"
for_each = ["data/*.txt", "data/*.xml"]
tool = "gen"
args = ["${item}", "${out:gen/${stem}.cpp}", "${name}"]
outputs = ["gen/${stem}.cpp"]
)";
    auto tc = fakeMsvc();
    auto p = makeProject("for-each", kToml, {"gen.cpp", "main.cpp", "data/b.txt", "data/a.v1.xml"});
    diag::Diagnostics d;
    auto pm = model::buildModel(p.m, *tc, "debug", d).value();
    const auto& app = target(pm, "app");
    REQUIRE(app.generates.size() == 2);
    const auto& g = app.generates[0];
    CHECK(g.name == "data:a.v1.xml");
    CHECK(g.toolTarget == target(pm, "gen").id);
    CHECK(fs::path(g.args[0]) == p.root / "data" / "a.v1.xml");
    CHECK(g.args[2] == "a.v1.xml");
    CHECK(g.outputs.front().ends_with("out/debug/gen/app/gen/a.v1.cpp"));
    CHECK(app.sources.size() == 3);  // main.cpp and the two generated ones
    CHECK(std::ranges::any_of(pm.globDirs, [](const std::string& s) { return s.ends_with("/data"); }));

    auto clash = makeProject("for-each-clash", kToml, {"gen.cpp", "main.cpp", "data/a.txt", "data/a.xml"});
    diag::Diagnostics d2;
    CHECK_FALSE(model::buildModel(clash.m, *tc, "debug", d2).has_value());
    REQUIRE_FALSE(d2.items().empty());
    CHECK(d2.items().front().code == "E0607");
}
