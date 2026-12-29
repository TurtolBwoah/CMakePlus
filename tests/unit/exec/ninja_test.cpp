#include "catch_amalgamated.hpp"

#include <windhover/exec/ninja.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/export/export.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace windhover;
namespace fs = std::filesystem;

namespace {

graph::Graph skeleton(bool msvc, const char* deployFrom = nullptr, bool cache = false, bool ownCache = false,
                      bool clang = false) {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) /
                          (std::string(msvc ? "sk-msvc" : "sk-gcc") + (cache ? "-cache" : "") + (ownCache ? "-own" : "") + (clang ? "-clang" : ""));
    fs::remove_all(root);
    for (const char* f : {"m/vec.cpp", "r/canvas.cpp", "a/main.cpp", "a/with space.cpp", "tools/sccache"}) {
        fs::create_directories((root / f).parent_path());
        std::ofstream(root / f) << "int x;\n";
    }
    diag::Diagnostics d;
    std::string toml = R"(format = 1
[project]
name = "skeleton"
[target.mathlib]
type = "static"
sources = ["m/*.cpp"]
[target.render]
type = "shared"
sources = ["r/*.cpp"]
public_deps = ["mathlib"]
[target.app]
type = "executable"
sources = ["a/*.cpp"]
deps = ["render"]
)";
    if (ownCache) toml += "[cache]\nbackend = \"windhover\"\n";
    if (cache) toml += "[cache]\nbackend = \"sccache\"\nprogram = \"tools/sccache\"\nremote = \"redis://cache.example\"\nmode = \"read-only\"\n";
    auto m = manifest::parse(toml, "windhover.toml", d);
    REQUIRE(m);
    m->dir = root;
    std::unique_ptr<toolchain::Toolchain> tc;
    if (msvc) {
        toolchain::MsvcInstall mi;
        mi.clPath = "C:/VS/cl.exe";
        mi.linkPath = "C:/VS/link.exe";
        mi.libPath = "C:/VS/lib.exe";
        mi.showIncludesPrefix = "Note: including file:";
        tc = toolchain::makeMsvc(mi);
    } else {
        toolchain::GccInstall gi;
        gi.cc = "/usr/bin/gcc";
        gi.cxx = "/usr/bin/g++";
        gi.ar = "/usr/bin/ar";
        gi.targetTriple = "x86_64-linux-gnu";
        if (clang) {
            gi.family = toolchain::Family::Clang;
            gi.version = "23.1.7";
        }
        tc = toolchain::makeGcc(gi);
    }
    auto pm = model::buildModel(*m, *tc, "debug", d);
    REQUIRE(pm);
    for (auto& t : pm->targets)
        if (t.name == "app" && deployFrom) t.runtimeSearchDirs = {deployFrom};
    auto g = graph::plan(*pm, *tc);
    REQUIRE(g);
    return std::move(*g);
}

bool contains(const std::string& hay, std::string_view needle) { return hay.find(needle) != std::string::npos; }

}  // namespace

TEST_CASE("emitNinja: Windhover's own cache wraps compiles, archives and full links") {
    const exec::Tools tools{"/usr/bin/ninja", "/opt/windhover"};
    {
        const auto g = skeleton(false, nullptr, false, true);
        CHECK(g.meta().ownCache);
        const std::string text = exec::emitNinja(g, tools);
        INFO(text);
        // Compiles: two-level keys, the depfile stored with the object.
        CHECK(contains(text, "/opt/windhover __cache --key "));
        CHECK(contains(text, "--direct --in m/vec.cpp --out out/debug/obj/mathlib/"));
        CHECK(contains(text, "--deps gcc --depfile out/debug/obj/mathlib/"));
        CHECK(contains(text, "--log out/debug/cache.log"));
        CHECK_FALSE(contains(text, "__preserve-mtime"));
        // Links: declared inputs in a spec file. Thin archives are not cached.
        std::size_t specs = 0;
        for (const auto& a : g.actions()) {
            if (a.kind == graph::ActionKind::Compile) CHECK(a.cache == graph::ActionCache::Direct);
            if (a.kind == graph::ActionKind::Archive) CHECK(a.cache == graph::ActionCache::None);
            if (a.kind == graph::ActionKind::Link) {
                CHECK(a.cache == graph::ActionCache::Declared);
                const std::string spec = exec::cacheSpecPath(g, a);
                CHECK(contains(text, "--spec " + spec.substr(g.meta().root.size() + 1)));
                ++specs;
            }
        }
        CHECK(specs == 2);
        // graph.bin keeps the policy.
        fp::Hash256 key;
        auto back = graph::Graph::deserialize(g.serialize(key), key);
        REQUIRE(back);
        CHECK(back->meta().ownCache);
        for (std::size_t i = 0; i < g.actions().size(); ++i) CHECK(back->actions()[i].cache == g.actions()[i].cache);
    }
    {
        // MSVC Debug links incrementally (.ilk): never cached; /Z7 compiles are.
        const auto g = skeleton(true, nullptr, false, true);
        for (const auto& a : g.actions()) {
            if (a.kind == graph::ActionKind::Link) CHECK(a.cache == graph::ActionCache::None);
            if (a.kind == graph::ActionKind::Compile) CHECK(a.cache == graph::ActionCache::Direct);
        }
        const std::string text = exec::emitNinja(g, tools);
        CHECK(contains(text, "--deps msvc --deps-prefix "));
        CHECK(contains(text, "Note: including file:"));
    }
    {
        // An MSVC precompiled header is stored with its object; MSVC modules are not stored.
        graph::GraphMeta meta;
        meta.ownCache = true;
        for (const bool module : {false, true}) {
            graph::GraphBuilder b(meta, true);
            graph::Action a;
            a.kind = graph::ActionKind::Pch;
            a.argv = {"cl.exe", module ? "/interface" : "/Ycstd.hxx", "/c", "x.cxx"};
            b.addAction(a);
            const auto g = std::move(b).freeze();
            REQUIRE(g);
            CHECK(g->actions()[0].cache == (module ? graph::ActionCache::None : graph::ActionCache::Direct));
        }
    }
    {
        // Without [cache] backend = "windhover" nothing changes.
        const auto g = skeleton(false);
        for (const auto& a : g.actions()) CHECK(a.cache == graph::ActionCache::None);
        CHECK_FALSE(contains(exec::emitNinja(g, tools), "__cache"));
    }
}

TEST_CASE("ninja escaping") {
    CHECK(exec::ninjaEscapePath("a b:c$d") == "a$ b$:c$$d");
    CHECK(exec::ninjaEscapeValue("echo $x\nnext") == "echo $$x next");
}

TEST_CASE("emitNinja: MSVC rules, restat and order-only edges") {
    const auto g = skeleton(true);
    const std::string n = exec::emitNinja(g, {"/opt/ninja", "/opt/windhover"});
    CHECK(contains(n, "builddir = out/debug\n"));
    CHECK(contains(n, "  deps = msvc\n  msvc_deps_prefix = Note: including file:\n"));
    CHECK(contains(n, "rule link_restat\n  command = $cmd\n  description = $desc\n  restat = 1\n"));
    CHECK(contains(n, "build out/debug/bin/render.dll | out/debug/lib/render.lib"));
    CHECK(contains(n, "__preserve-mtime out/debug/lib/render.lib -- C:/VS/link.exe /nologo @out/debug/rsp/"));
    CHECK(contains(n, "|| out/debug/bin/render.dll\n"));
    CHECK(contains(n, "  pool = link\n"));
    CHECK(contains(n, "build all: phony"));
    CHECK(contains(n, "default all\n"));
    CHECK(contains(n, "  coff_library = 1\n"));
    // Spaces in paths are escaped on build lines.
    CHECK(contains(n, "a/with$ space.cpp"));
    // Deterministic.
    CHECK(exec::emitNinja(g, {"/opt/ninja", "/opt/windhover"}) == n);
}

TEST_CASE("emitNinja: GCC depfiles") {
    const auto g = skeleton(false);
    const std::string n = exec::emitNinja(g, {"/opt/ninja", "/opt/windhover"});
    CHECK(contains(n, "  deps = gcc\n  depfile = $out.d\n"));
    // Early cutoff: restat compiles; the vendored Ninja next to windhover keeps
    // unchanged objects' mtimes itself (Doc 19 P4b).
    CHECK(contains(n, "rule compile_restat\n  command = $cmd\n  description = CXX $in\n  deps = gcc\n  depfile = $out.d\n  restat = 1\n"));
#ifdef _WIN32
    CHECK(contains(n, ": compile_restat "));
    // The command keeps the wrapper; the vendored Ninja leaves it out when it can.
    CHECK(contains(n, "__preserve-mtime"));
    CHECK(contains(n, ".o --\n  preserve = 1\n"));
#else
    CHECK(contains(n, "depfile = $out.d\n  restat = 1\n  preserve = 1\n"));
    CHECK(contains(n, ": compile_dwo "));
    CHECK_FALSE(contains(n, "__preserve-mtime"));
    CHECK(contains(n, "  thin_archive = 1\n"));
    // It also deletes archives before `ar` itself, and limits links by memory.
    CHECK(contains(n, "  remove_first = 1\n"));
    CHECK_FALSE(contains(n, "rm -f"));
#endif
    CHECK(contains(n, "  pool = link\n  link_memory = "));
    // Another Ninja: the mtime-preserving wrapper.
    const std::string other = exec::emitNinja(g, {"/usr/bin/ninja", "/opt/windhover"});
    CHECK(contains(other, "  cmd = /opt/windhover __preserve-mtime out/debug/obj/"));
    // Our Ninja leaves the wrapper out when no output exists yet.
    CHECK(contains(other, "  wrapper = /opt/windhover __preserve-mtime out/debug/obj/"));
    CHECK(contains(other, ".o --\n"));
    CHECK_FALSE(contains(other, "preserve = 1"));
    CHECK_FALSE(contains(other, "remove_first"));
    CHECK_FALSE(contains(other, "thin_archive"));
    CHECK_FALSE(contains(other, "link_memory"));
}

TEST_CASE("ltoLinksAtOnce: by cores and memory") {
    CHECK(exec::ltoLinksAtOnce(4, 16384, false) == 2);
    CHECK(exec::ltoLinksAtOnce(4, 16384, true) == 4);
    CHECK(exec::ltoLinksAtOnce(4, 8192, false) == 1);
    CHECK(exec::ltoLinksAtOnce(4, 8192, true) == 2);
    CHECK(exec::ltoLinksAtOnce(16, 32768, false) == 4);
    CHECK(exec::ltoLinksAtOnce(16, 32768, true) == 9);
    CHECK(exec::ltoLinksAtOnce(1, 1024, true) == 1);
}

TEST_CASE("compile_commands.json lists every compile with arguments") {
    const auto g = skeleton(true);
    const std::string j = exporter::compileCommandsJson(g);
    CHECK(j.starts_with("[\n  {\n    \"directory\": "));
    CHECK(contains(j, "\"arguments\": [\"C:/VS/cl.exe\", \"/nologo\""));
    CHECK(contains(j, "with space.cpp\""));
    std::size_t entries = 0;
    for (std::size_t p = 0; (p = j.find("\"file\"", p)) != std::string::npos; ++p) ++entries;
    CHECK(entries == 4);
    CHECK(exporter::jsonEscape("a\"b\\c\n\x01") == "a\\\"b\\\\c\\n\\u0001");
}

TEST_CASE("compile_commands.json leaves out what older Clang tools reject") {
    const auto g = skeleton(false, nullptr, false, false, /*clang=*/true);
    CHECK(contains(exec::emitNinja(g, {"/opt/ninja", "/opt/windhover"}), "-Xclang -gsrc-hash=none"));
    const std::string j = exporter::compileCommandsJson(g);
    CHECK(contains(j, "\"-g\""));
    CHECK_FALSE(contains(j, "-Xclang"));
    CHECK_FALSE(contains(j, "-gsrc-hash"));
}

TEST_CASE("emitNinja: [cache] launcher prefixes compiles only") {
    for (bool msvc : {false, true}) {
        const auto g = skeleton(msvc, nullptr, true);
        const std::string launcher = g.meta().compilerLauncher;
        REQUIRE(launcher.ends_with("/tools/sccache"));
        const std::string n = exec::emitNinja(g, {"/opt/ninja", "/opt/windhover"});
        std::size_t compiles = 0, prefixed = 0;
        for (std::size_t p = 0; (p = n.find("\n  cmd = ", p)) != std::string::npos; ++p) {
            const std::size_t eol = n.find('\n', p + 1);
            const std::string line = n.substr(p + 9, eol - p - 9);
            const bool compile = contains(line, msvc ? " /c " : " -c ");
            compiles += compile;
            if (line.find("sccache") != std::string::npos) {
                ++prefixed;
                CHECK(compile);
            }
        }
        CHECK(compiles == 4);
        CHECK(prefixed == 4);
        // compile_commands.json shows the real compiler, not the launcher.
        CHECK_FALSE(contains(exporter::compileCommandsJson(g), "sccache"));
        // [cache] remote: ninja runs with the toolchain (or inherited) environment
        // plus the launcher's variables, which survive graph.bin.
        const auto env = exec::ninjaEnvironment(g);
        REQUIRE(env);
        const auto get = [&](std::string_view k) -> std::string {
            for (const auto& [n, v] : *env)
                if (n == k) return v;
            return "<unset>";
        };
        CHECK(get("SCCACHE_REDIS_ENDPOINT") == "redis://cache.example");
        CHECK(get("SCCACHE_REDIS_RW_MODE") == "READ_ONLY");
        CHECK(get("SCCACHE_BASEDIRS") != "<unset>");
        if (g.meta().env.empty()) CHECK(env->size() > 3);  // the inherited environment is kept
        else CHECK(env->size() >= g.meta().env.size() + 3);
        CHECK(std::ranges::is_sorted(*env));
        fp::Hash256 key{}, back{};
        auto g2 = graph::Graph::deserialize(g.serialize(key), back);
        REQUIRE(g2);
        CHECK(g2->meta().launcherEnv == g.meta().launcherEnv);
    }
    CHECK_FALSE(exec::ninjaEnvironment(skeleton(false)));  // nothing to add: inherit
}

TEST_CASE("ninjaEnvironment: Windhover's own variables come from now, not the saved toolchain environment") {
    graph::GraphMeta meta;
    meta.env = {{"WINDHOVER_STALE_SETTING", "1"}, {"KESTREL_STALE_SETTING", "1"}, {"CMAKEPLUS_STALE_SETTING", "1"}, {"PATH", "C:/msvc/bin"}};
    auto g = graph::GraphBuilder(meta, false).freeze();
    REQUIRE(g);
    const auto env = exec::ninjaEnvironment(*g);
    REQUIRE(env);
    CHECK(std::ranges::none_of(*env, [](const auto& e) { return e.first.ends_with("_STALE_SETTING"); }));
    CHECK(std::ranges::count(*env, std::pair<std::string, std::string>{"PATH", "C:/msvc/bin"}) == 1);
}

TEST_CASE("Visual Studio Open Folder files") {
    const auto g = skeleton(true);
    const auto f = exporter::visualStudioFiles({&g}, "C:/tools/wind.exe");
    CHECK(contains(f.tasks, "\"command\": \"C:\\\\tools\\\\wind.exe\""));
    CHECK(contains(f.tasks, "\"contextType\": \"build\""));
    CHECK(contains(f.tasks, "\"contextType\": \"clean\""));
    CHECK(contains(f.launch, "\"project\": \"out\\\\debug\\\\bin\\\\app.exe\""));
    CHECK(contains(f.launch, "\"name\": \"app (debug)\""));
    CHECK_FALSE(contains(f.launch, "render.dll"));  // only programs are launchable
    CHECK(contains(f.cppProperties, "\"intelliSenseMode\": \"windows-msvc-x64\""));
    CHECK(contains(f.cppProperties, "\"name\": \"debug\""));
    CHECK(contains(f.cppProperties, "\"includePath\": ["));
}

TEST_CASE("target graph DOT") {
    const auto dot = exporter::targetGraphDot(skeleton(true));
    CHECK(contains(dot, "\"app\" -> \"render\";"));
    CHECK(contains(dot, "\"render\" -> \"mathlib\";"));
}

namespace {

// Builds a minimal COFF archive with one short import object and one COFF
// object, using the given timestamps.
std::string fakeImportLib(std::uint32_t memberDate, std::uint32_t objTime, char payload = 'x') {
    auto member = [&](std::string name, const std::string& body) {
        std::string h = name;
        h.resize(16, ' ');
        std::string date = std::to_string(memberDate);
        date.resize(12, ' ');
        h += date;
        h += std::string("0     0     644     ");
        std::string size = std::to_string(body.size());
        size.resize(10, ' ');
        h += size;
        h += "`\n";
        std::string m = h + body;
        if (body.size() % 2) m += '\n';
        return m;
    };
    auto le32 = [](std::uint32_t v) {
        std::string s(4, '\0');
        for (int i = 0; i < 4; ++i) s[static_cast<std::size_t>(i)] = static_cast<char>(v >> (8 * i));
        return s;
    };
    // Short import: Sig1=0 Sig2=0xFFFF Version=0 Machine=0x8664 TimeDateStamp SizeOfData Ordinal Type
    std::string imp = std::string("\x00\x00\xFF\xFF\x00\x00\x64\x86", 8) + le32(objTime) + le32(4) +
                      std::string("\x00\x00\x00\x00", 4) + "f\0r.dll\0";
    // COFF object: Machine NumberOfSections TimeDateStamp ...
    std::string obj = std::string("\x64\x86\x00\x00", 4) + le32(objTime) + std::string(12, '\0') + payload;
    return "!<arch>\n" + member("r.dll/", imp) + member("r.dll/", obj);
}

}  // namespace

TEST_CASE("import libraries compare equal modulo timestamps") {
    const auto a = fakeImportLib(1000, 0x11111111);
    const auto b = fakeImportLib(2000, 0x22222222);
    const auto c = fakeImportLib(2000, 0x22222222, 'y');
    CHECK(a != b);
    CHECK(exec::importLibsEquivalent(a, b));
    CHECK_FALSE(exec::importLibsEquivalent(a, c));
    CHECK_FALSE(exec::importLibsEquivalent("not an archive", "not an archivX"));
    CHECK(exec::importLibsEquivalent("same", "same"));
}

TEST_CASE("objects compare equal modulo the COFF timestamp (early cutoff)") {
    const auto obj = [](std::uint16_t machine, std::uint32_t stamp, char payload) {
        std::string o(64, '\0');
        o[0] = static_cast<char>(machine & 0xFF);
        o[1] = static_cast<char>(machine >> 8);
        for (int i = 0; i < 4; ++i) o[4 + i] = static_cast<char>((stamp >> (8 * i)) & 0xFF);
        o[40] = payload;
        return o;
    };
    CHECK(exec::outputsEquivalent(obj(0x8664, 1, 'x'), obj(0x8664, 2, 'x')));
    CHECK_FALSE(exec::outputsEquivalent(obj(0x8664, 1, 'x'), obj(0x8664, 2, 'y')));
    // Not a COFF object (e.g. ELF): only byte equality counts.
    CHECK_FALSE(exec::outputsEquivalent(obj(0x457f, 1, 'x'), obj(0x457f, 2, 'x')));
    CHECK(exec::outputsEquivalent(obj(0x457f, 1, 'x'), obj(0x457f, 1, 'x')));
    // What an incremental link.exe takes for the same library member.
    CHECK(exec::sameCoffTimestamp(obj(0x8664, 1, 'x'), obj(0x8664, 1, 'y')));
    CHECK_FALSE(exec::sameCoffTimestamp(obj(0x8664, 1, 'x'), obj(0x8664, 2, 'x')));
    CHECK_FALSE(exec::sameCoffTimestamp(obj(0x457f, 1, 'x'), obj(0x457f, 1, 'y')));
    CHECK_FALSE(exec::sameCoffTimestamp(obj(0x8664, 0, 'x'), obj(0x8664, 0, 'y')));  // clang-cl /Brepro
    // /bigobj: Sig1 = 0, Sig2 = 0xFFFF, timestamp at offset 8.
    auto big1 = std::string(64, '\0'), big2 = big1;
    for (auto* b : {&big1, &big2}) {
        (*b)[2] = '\xFF';
        (*b)[3] = '\xFF';
    }
    big1[8] = 1;
    big2[8] = 2;
    CHECK(exec::outputsEquivalent(big1, big2));
    big2[50] = 'z';
    CHECK_FALSE(exec::outputsEquivalent(big1, big2));
    CHECK(exec::outputsEquivalent(fakeImportLib(1, 2), fakeImportLib(3, 4)));
}

TEST_CASE("waitForNewSecond: the next write gets a later second") {
    const auto f = fs::path(WINDHOVER_TEST_TMP) / "new-second.obj";
    fs::create_directories(f.parent_path());
    REQUIRE(platform::atomicWrite(f, "x"));
    const auto before = platform::statFile(f).mtimeNs;
    exec::waitForNewSecond({f.string(), "does-not-exist"});
    REQUIRE(platform::atomicWrite(f, "y"));
    CHECK(platform::statFile(f).mtimeNs / 1'000'000'000 > before / 1'000'000'000);
}

TEST_CASE("__preserve-mtime keeps the old mtime when the content is equivalent") {
    const fs::path dir = fs::path(WINDHOVER_TEST_TMP) / "preserve";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path f = dir / "x.lib";
    { std::ofstream(f, std::ios::binary) << "content"; }
    const auto old = fs::last_write_time(f) - std::chrono::hours(1);
    fs::last_write_time(f, old);
#ifdef _WIN32
    const std::string w = fs::path(f).make_preferred().string();  // copy reads "/a" as a switch
    const std::vector<std::string> same{"cmd.exe", "/d", "/c", "copy /y " + w + " " + w + ".tmp >nul && move /y " + w + ".tmp " + w + " >nul"};
    const std::vector<std::string> diff{"cmd.exe", "/d", "/c", "echo changed> " + w};
#else
    const std::vector<std::string> same{"/bin/sh", "-c", "cp '" + f.string() + "' t.tmp && mv t.tmp '" + f.string() + "'"};
    const std::vector<std::string> diff{"/bin/sh", "-c", "echo changed > '" + f.string() + "'"};
#endif
    auto r = exec::runPreservingMtime({f.string()}, same);
    REQUIRE(r);
    CHECK(*r == 0);
    CHECK((fs::last_write_time(f) == old));
    auto r2 = exec::runPreservingMtime({f.string()}, diff);
    REQUIRE(r2);
    CHECK((fs::last_write_time(f) != old));
}

TEST_CASE("emitNinja: DLL deployment edges") {
    const auto g = skeleton(true, "C:/vcpkg/installed/x64/debug/bin");
    const std::string n = exec::emitNinja(g, {"/opt/ninja", "/opt/windhover"});
    CHECK(contains(n, "rule deploy\n  command = $cmd\n  description = $desc\n  restat = 1\n  deps = gcc\n  depfile = $depfile\n"));
    CHECK(contains(n, "build out/debug/obj/app/deploy.stamp: deploy out/debug/bin/app.exe\n"));
    CHECK(contains(n, "__deploy-dlls out/debug/bin/app.exe out/debug/obj/app/deploy.stamp "
                      "out/debug/obj/app/deploy.stamp.d -- C:/vcpkg/installed/x64/debug/bin"));
    CHECK(contains(n, "  depfile = out/debug/obj/app/deploy.stamp.d\n"));
}

TEST_CASE("unityCulprits: the sources whose errors broke a unity chunk") {
    const std::vector<std::string> m{"/p/src/a.cpp", "/p/src/b.cpp", "/p/src/c.cpp"};
    const auto of = [&](std::string_view text) { return exec::unityCulprits(text, m); };
    // The second definition is at fault, not the first, which a note names.
    CHECK(of("In file included from out/unity_1.cxx:3:\n/p/src/b.cpp:1:12: error: redefinition of 'helper'\n"
             "    1 | static int helper()\nIn file included from out/unity_1.cxx:2:\n"
             "/p/src/a.cpp:1:12: note: previous definition is here\n") == std::set<std::size_t>{1});
    // In a header: the source that includes it.
    CHECK(of("In file included from /p/src/c.cpp:1,\n                 from out/unity_1.cxx:4:\n/p/inc/h.h:7:1: error: expected ';'\n") ==
          std::set<std::size_t>{2});
    CHECK(of("D:/x/unity_1.cxx\n/p/src/b.cpp(3): error C2084: function already has a body\n") == std::set<std::size_t>{1});
    CHECK(of("/p/src/a.cpp:1:1: warning: unused\n").empty());
    CHECK(of("cc1plus: error: out of memory\n").empty());
}
