#include "catch_amalgamated.hpp"

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/graph/graph.hpp>
#include <cmakeplus/graph/shared_functions.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>

using namespace cmakeplus;
using namespace cmakeplus::graph;
namespace fs = std::filesystem;

namespace {

std::unique_ptr<toolchain::Toolchain> fakeMsvc() {
    toolchain::MsvcInstall mi;
    mi.clPath = "C:/VS/cl.exe";
    mi.linkPath = "C:/VS/link.exe";
    mi.libPath = "C:/VS/lib.exe";
    mi.fingerprint = fp::hashBytes("msvc");
    return toolchain::makeMsvc(mi);
}

std::unique_ptr<toolchain::Toolchain> fakeGcc() {
    toolchain::GccInstall gi;
    gi.cc = "/usr/bin/gcc";
    gi.cxx = "/usr/bin/g++";
    gi.ar = "/usr/bin/ar";
    gi.targetTriple = "x86_64-linux-gnu";
    gi.fingerprint = fp::hashBytes("gcc");
    return toolchain::makeGcc(gi);
}

model::ProjectModel skeletonModel(const toolchain::Toolchain& tc) {
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "skeleton";
    fs::remove_all(root);
    for (const char* f : {"m/vec.cpp", "r/canvas.cpp", "r/format.cpp", "a/main.cpp", "a/other/main.cpp"}) {
        fs::create_directories((root / f).parent_path());
        std::ofstream(root / f) << "int x;\n";
    }
    diag::Diagnostics d;
    auto m = manifest::parse(R"(format = 1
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
sources = ["a/**/*.cpp"]
deps = ["render"]
)", "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    auto pm = model::buildModel(*m, tc, "debug", d);
    REQUIRE(pm);
    return std::move(*pm);
}

const Action& find(const Graph& g, std::string_view descPrefix) {
    for (const auto& a : g.actions())
        if (a.description.starts_with(descPrefix)) return a;
    FAIL("no action " << descPrefix);
    throw;
}

}  // namespace

TEST_CASE("plan: MSVC skeleton graph") {
    auto tc = fakeMsvc();
    auto g = plan(skeletonModel(*tc), *tc);
    REQUIRE(g);
    // 5 compiles + 1 archive + 2 links
    CHECK(g->actions().size() == 8);
    CHECK(g->targets().size() == 3);
    const auto& link = find(*g, "LINK out/debug/bin/render.dll");
    CHECK(link.restat);
    CHECK(link.pool == "link");
    REQUIRE(link.preserveIfEquivalent.size() == 1);
    CHECK(g->artifact(link.preserveIfEquivalent[0]).path.ends_with("out/debug/lib/render.lib"));
    // app links against the import library, not the DLL, and waits for the DLL (order-only).
    const auto& app = find(*g, "LINK out/debug/bin/app.exe");
    bool importLibInput = false;
    for (auto in : app.inputs) importLibInput |= g->artifact(in).path.ends_with("lib/render.lib");
    CHECK(importLibInput);
    REQUIRE(app.orderOnly.size() == 1);
    CHECK(g->artifact(app.orderOnly[0]).path.ends_with("bin/render.dll"));
    // Two sources with the same stem get distinct object names.
    std::vector<std::string> objs;
    for (const auto& a : g->actions())
        if (a.kind == ActionKind::Compile && a.description.find("main.cpp") != std::string::npos)
            objs.push_back(g->artifact(a.outputs[0]).path);
    REQUIRE(objs.size() == 2);
    CHECK(objs[0] != objs[1]);
    CHECK(objs[0].ends_with("_main.obj"));
    // Response files are named by content.
    CHECK(link.rspPath.find("/out/debug/rsp/") != std::string::npos);
}

TEST_CASE("plan: a static library without sources is not archived or linked (MSVC writes no .lib)") {
    auto tc = fakeMsvc();
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "flagsonly";
    fs::remove_all(root);
    fs::create_directories(root / "a");
    std::ofstream(root / "a/main.cpp") << "int main() {}\n";
    diag::Diagnostics d;
    auto m = manifest::parse(R"(format = 1
[project]
name = "flagsonly"
[target.flags]
type = "static"
public.compile_options = ["/utf-8"]
[target.app]
type = "executable"
sources = ["a/main.cpp"]
deps = ["flags"]
)", "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    auto pm = model::buildModel(*m, *tc, "debug", d);
    REQUIRE(pm);
    auto g = plan(*pm, *tc);
    REQUIRE(g);
    for (const auto& a : g->actions()) CHECK(a.kind != ActionKind::Archive);
    const auto& app = find(*g, "LINK out/debug/bin/app.exe");
    CHECK(app.rspContent.find("flags.lib") == std::string::npos);
    for (auto in : app.inputs) CHECK_FALSE(g->artifact(in).path.ends_with("flags.lib"));
    // The flags still reach the compile, and graph.bin round-trips.
    const auto& cxx = find(*g, "CXX a/main.cpp");
    CHECK((std::ranges::find(cxx.argv, "/utf-8") != cxx.argv.end() || cxx.rspContent.find("/utf-8") != std::string::npos));
    fp::Hash256 key;
    CHECK(Graph::deserialize(g->serialize(fp::hashBytes("inputs")), key));
}

TEST_CASE("plan: clang-cl gets PDBs, import libraries and early cutoff like MSVC") {
    toolchain::ClangClInstall ci;
    ci.msvc.clPath = "C:/VS/cl.exe";
    ci.msvc.linkPath = "C:/VS/link.exe";
    ci.msvc.libPath = "C:/VS/lib.exe";
    ci.clangClPath = "C:/LLVM/clang-cl.exe";
    ci.linkerPath = "C:/LLVM/lld-link.exe";
    ci.archiverPath = "C:/LLVM/llvm-lib.exe";
    ci.lldLink = true;
    ci.fingerprint = fp::hashBytes("clang-cl");
    auto tc = toolchain::makeClangCl(ci);
    auto g = plan(skeletonModel(*tc), *tc);
    REQUIRE(g);
    const auto& app = find(*g, "LINK out/debug/bin/app.exe");
    bool pdb = false;
    for (auto o : app.implicitOutputs) pdb |= g->artifact(o).path.ends_with("bin/app.pdb");
    CHECK(pdb);
    CHECK(find(*g, "LINK out/debug/bin/render.dll").preserveIfEquivalent.size() == 1);
    const auto& cc = find(*g, "CXX m/vec.cpp");
    CHECK(cc.argv.front() == "C:/LLVM/clang-cl.exe");
    CHECK(cc.restat);
    CHECK(cc.depsStyle == toolchain::DepsStyle::MsvcShowIncludes);
}

TEST_CASE("plan: GCC uses depfiles and links the .so directly") {
    auto tc = fakeGcc();
    auto g = plan(skeletonModel(*tc), *tc);
    REQUIRE(g);
    const auto& cc = find(*g, "CXX m/vec.cpp");
    CHECK(cc.depsStyle == toolchain::DepsStyle::GccDepfile);
    CHECK(cc.depfile.ends_with(".o.d"));
    const auto& app = find(*g, "LINK out/debug/bin/app");
    bool soInput = false;
    for (auto in : app.inputs) soInput |= g->artifact(in).path.ends_with("bin/librender.so");
    CHECK(soInput);
    CHECK(find(*g, "LIB out/debug/lib/libmathlib.a").removeOutputFirst);
}

TEST_CASE("plan: incremental MSVC links get the object with the last function") {
    auto tc = fakeMsvc();
    auto pm = skeletonModel(*tc);
    const auto links = [&](bool expected) {
        auto g = plan(pm, *tc);
        REQUIRE(g);
        const std::string path = g->meta().buildDir + "/last_function.obj";
        CHECK(std::ranges::count(g->meta().files, path, [](const auto& f) { return f.first; }) == (expected ? 1 : 0));
        for (const char* link : {"LINK out/debug/bin/render", "LINK out/debug/bin/app"}) {
            const auto& a = find(*g, link);
            CHECK((a.rspContent.find("last_function.obj") != std::string::npos) == expected);
            CHECK(std::ranges::any_of(a.inputs, [&](auto i) { return g->artifact(i).path == path; }) == expected);
        }
        CHECK(find(*g, "LIB ").rspContent.find("last_function.obj") == std::string::npos);
    };
    links(true);
    for (auto& t : pm.targets) t.link.deterministic = true;  // full links
    links(false);
}

TEST_CASE("identity changes when anything in the command changes") {
    auto tc = fakeMsvc();
    auto pm = skeletonModel(*tc);
    auto g1 = plan(pm, *tc);
    pm.targets[0].compile.defines.push_back("NEW");
    auto g2 = plan(pm, *tc);
    REQUIRE(g1);
    REQUIRE(g2);
    CHECK(find(*g1, "CXX m/vec.cpp").identity != find(*g2, "CXX m/vec.cpp").identity);
    CHECK(find(*g1, "CXX r/canvas.cpp").identity == find(*g2, "CXX r/canvas.cpp").identity);
    CHECK(g1->contentHash() != g2->contentHash());
}

TEST_CASE("plan: component builds with MSVC export a static library's symbols from its objects") {
    auto tc = fakeMsvc();
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "component";
    fs::remove_all(root);
    fs::create_directories(root);
    for (const char* f : {"core.cpp", "tool.cpp", "app.cpp"}) std::ofstream(root / f) << "int x;\n";
    auto planWith = [&](const std::string& setting) {
        diag::Diagnostics d;
        auto m = manifest::parse("format = 1\n[project]\nname = \"c\"\n[configs.debug]\nlink_mode = \"component\"\n" + setting + R"(
[target.headers]
type = "static"
[target.core]
type = "static"
sources = ["core.cpp"]
deps = ["headers"]
[target.tool]
type = "executable"
host_tool = true
sources = ["tool.cpp"]
deps = ["core"]
[target.app]
type = "executable"
sources = ["app.cpp"]
[[target.app.generate]]
name = "g"
tool = "tool"
args = ["${out:g.h}"]
outputs = ["g.h"]
)", "cmakeplus.toml", d);
        REQUIRE(m);
        m->dir = root;
        auto pm = model::buildModel(*m, *tc, "debug", d);
        REQUIRE(pm);
        auto g = plan(*pm, *tc);
        REQUIRE(g);
        return std::move(*g);
    };
    const auto g = planWith("");
    const auto& exports = find(g, "EXPORTS core");
    CHECK(exports.restat);
    const auto def = exports.outputs.at(0);
    CHECK(g.artifact(def).path.ends_with("/out/debug/obj/core/exports.def"));
    const auto& dll = find(g, "LINK out/debug/bin/core.dll");
    CHECK(dll.rspContent.contains("/DEF:" + g.artifact(def).path));
    CHECK(std::ranges::find(dll.implicitInputs, def) != dll.implicitInputs.end());
    // The generator loads core.dll: new code in it may change what it writes.
    const auto& gen = find(g, "GEN app/g");
    CHECK(std::ranges::find(gen.implicitInputs, dll.outputs.at(0)) != gen.implicitInputs.end());
    // Nothing to put in a DLL: stays a static library without a file.
    for (const auto& a : g.actions()) CHECK_FALSE(a.description.contains("headers"));

    for (const char* setting : {"lto = \"thin\"", "runtime = \"static-debug\""})
        CHECK(find(planWith(setting), "LIB out/debug/lib/core.lib").kind == ActionKind::Archive);
}

TEST_CASE("graph.bin round trip and corruption detection") {
    auto tc = fakeMsvc();
    auto g = plan(skeletonModel(*tc), *tc);
    REQUIRE(g);
    const auto key = fp::hashBytes("inputs");
    const std::string bytes = g->serialize(key);
    fp::Hash256 back;
    auto g2 = Graph::deserialize(bytes, back);
    REQUIRE(g2);
    CHECK(back == key);
    CHECK(g2->contentHash() == g->contentHash());
    CHECK(g2->actions().size() == g->actions().size());
    CHECK(g2->serialize(key) == bytes);
    CHECK(g2->meta().buildDir == g->meta().buildDir);
    CHECK(g2->topoOrder().size() == g->topoOrder().size());

    // Every truncation and many single bit flips are rejected.
    for (std::size_t n = 0; n < bytes.size(); n += 7) CHECK_FALSE(Graph::deserialize(bytes.substr(0, n), back));
    std::mt19937 rng(7);
    for (int i = 0; i < 200; ++i) {
        std::string bad = bytes;
        bad[rng() % bad.size()] ^= static_cast<char>(1 << (rng() % 8));
        CHECK_FALSE(Graph::deserialize(bad, back));
    }
}

TEST_CASE("test targets are executables that carry their test settings through graph.bin") {
    auto tc = fakeGcc();
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "tests";
    fs::remove_all(root);
    fs::create_directories(root / "t");
    std::ofstream(root / "t/a.cpp") << "int main() {}\n";
    diag::Diagnostics d;
    auto m = manifest::parse(R"(format = 1
[project]
name = "p"
[target.unit]
type = "test"
sources = ["t/*.cpp"]
[target.unit.test]
args = ["--fast"]
timeout = 30
working_dir = "t"
labels = ["quick"]
)", "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    auto pm = model::buildModel(*m, *tc, "debug", d);
    REQUIRE(pm);
    REQUIRE(pm->targets.size() == 1);
    CHECK(pm->targets[0].kind == model::TargetKind::Executable);
    REQUIRE(pm->targets[0].test);
    auto g = plan(*pm, *tc);
    REQUIRE(g);
    fp::Hash256 back;
    auto g2 = Graph::deserialize(g->serialize(fp::hashBytes("k")), back);
    REQUIRE(g2);
    REQUIRE(g2->targets().size() == 1);
    const auto& t = g2->targets()[0];
    REQUIRE(t.test);
    CHECK(t.test->args == std::vector<std::string>{"--fast"});
    CHECK(t.test->timeoutSeconds == 30);
    CHECK(t.test->labels == std::vector<std::string>{"quick"});
    CHECK(t.test->workingDir == fp::normalizePath(platform::toUtf8(root / "t")));
    CHECK(g2->artifact(t.primaryOutput).path.ends_with("/bin/unit"));
}

TEST_CASE("duplicate outputs are rejected (E2002)") {
    GraphBuilder b(GraphMeta{}, false);
    const auto src = b.artifact("/p/a.cpp", ArtifactKind::Source);
    const auto out = b.artifact("/p/out/a.o", ArtifactKind::Object);
    for (int i = 0; i < 2; ++i) {
        Action a;
        a.kind = ActionKind::Compile;
        a.description = "compile " + std::to_string(i);
        a.inputs = {src};
        a.outputs = {out};
        b.addAction(std::move(a));
    }
    auto g = std::move(b).freeze();
    REQUIRE_FALSE(g);
    CHECK(g.error().code == "E2002");
}

TEST_CASE("property: random DAGs freeze; injected cycles are always reported") {
    std::mt19937 rng(42);
    for (int iter = 0; iter < 100; ++iter) {
        const int n = 2 + static_cast<int>(rng() % 60);
        const bool injectCycle = iter % 2 == 1;
        GraphBuilder b(GraphMeta{}, false);
        std::vector<ArtifactId> outs;
        for (int i = 0; i < n; ++i) outs.push_back(b.artifact("/o/" + std::to_string(i), ArtifactKind::Object));
        // Action i consumes outputs of some j < i (a DAG by construction).
        int cycleFrom = -1, cycleTo = -1;
        if (injectCycle) {
            cycleTo = static_cast<int>(rng() % static_cast<unsigned>(n - 1));
            cycleFrom = cycleTo + 1 + static_cast<int>(rng() % static_cast<unsigned>(n - cycleTo - 1));
        }
        for (int i = 0; i < n; ++i) {
            Action a;
            a.description = "a" + std::to_string(i);
            for (int j = 0; j < i; ++j)
                if (rng() % 4 == 0) a.inputs.push_back(outs[static_cast<std::size_t>(j)]);
            if (i == cycleFrom) a.inputs.push_back(outs[static_cast<std::size_t>(cycleTo)]);
            // Back edge: cycleTo consumes cycleFrom's output, closing a cycle.
            if (i == cycleTo) a.inputs.push_back(outs[static_cast<std::size_t>(cycleFrom)]);
            a.outputs = {outs[static_cast<std::size_t>(i)]};
            b.addAction(std::move(a));
        }
        auto g = std::move(b).freeze();
        if (injectCycle) {
            REQUIRE_FALSE(g);
            CHECK(g.error().code == "E2001");
        } else {
            REQUIRE(g);
            // Topological order respects every edge.
            std::vector<std::size_t> pos(static_cast<std::size_t>(n));
            for (std::size_t k = 0; k < g->topoOrder().size(); ++k) pos[g->topoOrder()[k].v] = k;
            CHECK(g->topoOrder().size() == static_cast<std::size_t>(n));
            for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(n); ++i)
                for (auto in : g->action(ActionId{i}).inputs) CHECK(pos[g->producerOf(in).v] < pos[i]);
        }
    }
}

TEST_CASE("deploy actions follow links that use package DLL folders") {
    auto tc = fakeMsvc();
    auto pm = skeletonModel(*tc);
    for (auto& t : pm.targets)
        if (t.name == "app") t.runtimeSearchDirs = {"/vcpkg/x64/debug/bin"};
    auto g = plan(pm, *tc);
    REQUIRE(g);
    const auto& d = find(*g, "DLLS out/debug/bin/app.exe");
    CHECK(d.kind == ActionKind::Deploy);
    CHECK(d.restat);
    CHECK(d.argv == std::vector<std::string>{"/vcpkg/x64/debug/bin"});
    REQUIRE(d.inputs.size() == 1);
    CHECK(g->artifact(d.inputs[0]).path.ends_with("bin/app.exe"));
    REQUIRE(d.outputs.size() == 1);
    CHECK(g->artifact(d.outputs[0]).path.ends_with("obj/app/deploy.stamp"));
    CHECK(d.depfile.ends_with("obj/app/deploy.stamp.d"));
    // Building the target (and so testing it) includes the deployment.
    bool covered = false;
    for (const auto& t : g->targets())
        if (t.name == "app")
            for (auto o : t.outputs) covered |= o == d.outputs[0];
    CHECK(covered);
    // Survives graph.bin.
    fp::Hash256 key;
    auto back = Graph::deserialize(g->serialize(fp::hashBytes("k")), key);
    REQUIRE(back);
    CHECK(find(*back, "DLLS out/debug/bin/app.exe").argv == d.argv);
}

namespace {

// core: 6 C++ sources (one unity-excluded), 1 C source and a PCH; tool reuses it.
model::ProjectModel pchUnityModel(const toolchain::Toolchain& tc, bool unity) {
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / (unity ? "pch-unity" : "pch-only");
    fs::remove_all(root);
    for (const char* f : {"src/a.cpp", "src/b.cpp", "src/c.cpp", "src/d.cpp", "src/e.cpp", "src/alone.cpp", "src/x.c",
                          "src/pch.h", "tool/main.cpp"}) {
        fs::create_directories((root / f).parent_path());
        std::ofstream(root / f) << "int x;\n";
    }
    diag::Diagnostics d;
    std::string toml = R"(format = 1
[project]
name = "pu"
[target.core]
type = "executable"
sources = ["src/*.cpp", "src/*.c"]
pch = "src/pch.h"
unity_exclude = ["src/alone.cpp"]
[target.tool]
type = "executable"
sources = ["tool/*.cpp"]
pch_reuse_from = "core"
)";
    if (unity) toml += "[configs.debug]\nunity = { enabled = true, batch = 2 }\n";
    auto m = manifest::parse(toml, "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    auto pm = model::buildModel(*m, tc, "debug", d);
    for (const auto& e : d.items()) UNSCOPED_INFO(e.message);
    REQUIRE(pm);
    return std::move(*pm);
}

const Action* findAction(const Graph& g, std::string_view prefix) {
    for (const auto& a : g.actions())
        if (a.description.starts_with(prefix)) return &a;
    return nullptr;
}

bool has(const std::vector<std::string>& v, std::string_view s) { return std::ranges::find(v, s) != v.end(); }

}  // namespace

TEST_CASE("plan: GCC precompiled header, used by C++ only and by pch_reuse_from") {
    auto tc = fakeGcc();
    const auto pm = pchUnityModel(*tc, false);
    auto g = plan(pm, *tc);
    REQUIRE(g);
    const Action* pch = findAction(*g, "PCH src/pch.h");
    REQUIRE(pch);
    CHECK(pch->kind == ActionKind::Pch);
    const std::string wrapper = g->meta().buildDir + "/obj/core/pch/cmakeplus_pch.hxx";
    CHECK(has(pch->argv, "c++-header"));
    CHECK(g->artifact(pch->outputs.at(0)).path == wrapper + ".gch");
    REQUIRE(g->meta().files.size() == 1);
    CHECK(g->meta().files[0].first == wrapper);
    CHECK(g->meta().files[0].second.find("#include \"" + pm.root.generic_string() + "/src/pch.h\"") != std::string::npos);

    const Action* cxx = findAction(*g, "CXX src/a.cpp");
    REQUIRE(cxx);
    CHECK(has(cxx->argv, "-include"));
    CHECK(has(cxx->argv, wrapper));
    CHECK(std::ranges::find(cxx->implicitInputs, pch->outputs[0]) != cxx->implicitInputs.end());
    const Action* c = findAction(*g, "CC src/x.c");
    REQUIRE(c);
    CHECK_FALSE(has(c->argv, "-include"));
    // tool reuses core's PCH: no second PCH action.
    const Action* tool = findAction(*g, "CXX tool/main.cpp");
    REQUIRE(tool);
    CHECK(has(tool->argv, wrapper));
    CHECK(std::ranges::count_if(g->actions(), [](const Action& a) { return a.kind == ActionKind::Pch; }) == 1);
}

TEST_CASE("plan: a source two targets compile with the same command is compiled once") {
    auto tc = fakeGcc();
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "shared_objects";
    fs::remove_all(root);
    fs::create_directories(root);
    for (const char* f : {"main.cpp", "a.cpp", "b.cpp", "c.cpp"}) std::ofstream(root / f) << "int x;\n";
    diag::Diagnostics d;
    auto m = manifest::parse(R"(format = 1
[project]
name = "shared"
[target.t1]
type = "test"
sources = ["a.cpp", "main.cpp"]
[target.t2]
type = "test"
sources = ["b.cpp", "main.cpp"]
[target.t3]
type = "test"
sources = ["c.cpp", "main.cpp"]
defines = ["OTHER"]
)", "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    auto pm = model::buildModel(*m, *tc, "debug", d);
    REQUIRE(pm);
    auto g = plan(*pm, *tc);
    REQUIRE(g);
    // t1 and t2 share main.o; t3's define makes it another compile.
    CHECK(std::ranges::count_if(g->actions(), [](const Action& a) { return a.description == "CXX main.cpp"; }) == 2);
    const auto mainOf = [&](const char* link) {
        for (auto id : find(*g, link).inputs)
            if (g->artifact(id).path.ends_with("_main.o")) return id;
        return ArtifactId{};
    };
    REQUIRE(mainOf("LINK out/debug/bin/t1").valid());
    CHECK(mainOf("LINK out/debug/bin/t1") == mainOf("LINK out/debug/bin/t2"));
    CHECK_FALSE(mainOf("LINK out/debug/bin/t1") == mainOf("LINK out/debug/bin/t3"));
}

TEST_CASE("plan: MSVC precompiled header: /Yc stub, /Yu users, the PCH object is linked") {
    auto tc = fakeMsvc();
    const auto pm = pchUnityModel(*tc, false);
    auto g = plan(pm, *tc);
    REQUIRE(g);
    const std::string dir = g->meta().buildDir + "/obj/core/pch";
    const Action* pch = findAction(*g, "PCH src/pch.h");
    REQUIRE(pch);
    CHECK(has(pch->argv, "/Yc" + dir + "/cmakeplus_pch.hxx"));
    CHECK(has(pch->argv, "/Fp" + dir + "/core.pch"));
    CHECK(has(pch->argv, dir + "/cmakeplus_pch.cxx"));
    CHECK(g->artifact(pch->outputs.at(0)).path == dir + "/cmakeplus_pch.obj");
    CHECK(g->artifact(pch->implicitOutputs.at(0)).path == dir + "/core.pch");
    // The object goes through the helper that waits for link.exe's 1-second stamps.
    CHECK(pch->preserveIfEquivalent == pch->outputs);
    CHECK(pch->restat);
    CHECK(g->meta().files.size() == 3);
    const Action* cxx = findAction(*g, "CXX src/a.cpp");
    REQUIRE(cxx);
    CHECK(has(cxx->argv, "/Yu" + dir + "/cmakeplus_pch.hxx"));
    CHECK(has(cxx->argv, "/FI" + dir + "/cmakeplus_pch.hxx"));
    for (const char* link : {"LINK out/debug/bin/core.exe", "LINK out/debug/bin/tool.exe"}) {
        const Action* l = findAction(*g, link);
        REQUIRE(l);
        CHECK(std::ranges::find(l->inputs, pch->outputs[0]) != l->inputs.end());
    }
}

TEST_CASE("plan: MSVC std_pch targets with the same settings share one precompiled header") {
    auto tc = fakeMsvc();
    auto pm = pchUnityModel(*tc, false);
    auto& core = pm.targets.at(0);
    auto& tool = pm.targets.at(1);
    core.pch = model::Target::Pch{"", core.id, {"string", "vector"}};
    tool.pch = model::Target::Pch{"", tool.id, {"map"}};
    tool.compile.defines.push_back("TOOL=1");  // no standard header reads it
    auto g = plan(pm, *tc);
    REQUIRE(g);
    REQUIRE(std::ranges::count_if(g->actions(), [](const Action& a) { return a.kind == ActionKind::Pch; }) == 1);
    const Action& pch = *std::ranges::find_if(g->actions(), [](const Action& a) { return a.kind == ActionKind::Pch; });
    CHECK(pch.description.ends_with(" +1)"));
    CHECK_FALSE(has(pch.argv, "/DTOOL=1"));
    for (const char* link : {"LINK out/debug/bin/core.exe", "LINK out/debug/bin/tool.exe"}) {
        const Action* l = findAction(*g, link);
        REQUIRE(l);
        CHECK(std::ranges::count(l->inputs, pch.outputs[0]) == 1);
    }

    // A macro the Windows C runtime reads, or another compile setting: not shared.
    tool.compile.defines.push_back("WINAPI_FAMILY=2");
    g = plan(pm, *tc);
    REQUIRE(g);
    CHECK(std::ranges::count_if(g->actions(), [](const Action& a) { return a.kind == ActionKind::Pch; }) == 2);
}

TEST_CASE("plan: MSVC std_pch with <format>: its templates are compiled once, in a step of their own") {
    auto tc = fakeMsvc();
    auto pm = pchUnityModel(*tc, false);
    for (auto& t : pm.targets) t.compile.cxxStd = toolchain::CxxStd::Cxx20;
    pm.targets.at(0).pch = model::Target::Pch{"", pm.targets.at(0).id, {"format"}};
    pm.targets.at(1).pch = model::Target::Pch{"", pm.targets.at(1).id, {"map"}};
    auto g = plan(pm, *tc);
    REQUIRE(g);
    const auto text = [&](std::string_view name) {
        for (const auto& [path, content] : g->meta().files)
            if (path.ends_with(name)) return content;
        return std::string();
    };
    CHECK(text("/cmakeplus_pch.hxx").find("\nextern template std::string std::vformat(") != std::string::npos);
    CHECK(text("/cmakeplus_format.cxx").find("\ntemplate std::string std::vformat(") != std::string::npos);
    // Optimized programs would be slower without Clang's inlining.
    for (const char* name : {"/cmakeplus_pch.hxx", "/cmakeplus_format.cxx"})
        CHECK(text(name).find("!(defined(__clang__) && defined(__OPTIMIZE__))") != std::string::npos);
    const auto defs = std::ranges::find_if(g->actions(), [](const Action& a) { return a.description.starts_with("CXX std::format"); });
    REQUIRE(defs != g->actions().end());
    CHECK(std::ranges::any_of(defs->argv, [](const std::string& x) { return x.starts_with("/Yu"); }));
    // Every program and library that shares the header links it.
    for (const char* link : {"LINK out/debug/bin/core.exe", "LINK out/debug/bin/tool.exe"}) {
        const Action* l = findAction(*g, link);
        REQUIRE(l);
        CHECK(std::ranges::count(l->inputs, defs->outputs[0]) == 1);
    }
    // Before C++20 the header is empty.
    for (auto& t : pm.targets) t.compile.cxxStd = toolchain::CxxStd::Cxx17;
    g = plan(pm, *tc);
    REQUIRE(g);
    CHECK(text("/cmakeplus_format.cxx").empty());
}

TEST_CASE("plan: unity chunks C++ sources, keeps excluded and C files separate") {
    auto tc = fakeGcc();
    const auto pm = pchUnityModel(*tc, true);
    REQUIRE(pm.config.unity);
    auto g = plan(pm, *tc);
    REQUIRE(g);
    std::size_t unityActions = 0, members = 0;
    for (const auto& a : g->actions()) {
        if (a.kind != ActionKind::Compile) continue;
        if (a.unity) {
            ++unityActions;
            for (auto id : a.implicitInputs)
                if (g->artifact(id).kind == ArtifactKind::Source) ++members;
            CHECK(a.description.find("(unity, ") != std::string::npos);
            CHECK(has(a.argv, "-include"));  // unity chunks use the PCH too
        }
    }
    CHECK(findAction(*g, "CXX src/alone.cpp"));
    CHECK(findAction(*g, "CC src/x.c"));
    // a..e are 5 files; each either sits in a unity chunk or compiles alone.
    std::size_t alone = 0;
    for (const char* f : {"CXX src/a.cpp", "CXX src/b.cpp", "CXX src/c.cpp", "CXX src/d.cpp", "CXX src/e.cpp"})
        if (const Action* a = findAction(*g, f); a && !a->unity) ++alone;
    CHECK(members + alone == 5);
    CHECK(unityActions >= 1);
    // Unity files are written by cmakeplus and listed with their members.
    std::size_t unityFiles = 0;
    for (const auto& [path, content] : g->meta().files)
        if (path.find("/unity/unity_") != std::string::npos) {
            ++unityFiles;
            CHECK(content.find("#include \"") != std::string::npos);
        }
    CHECK(unityFiles == unityActions);
    // Deterministic, and it survives graph.bin.
    auto g2 = plan(pm, *tc);
    REQUIRE(g2);
    CHECK(g2->meta().files == g->meta().files);
    fp::Hash256 key;
    auto back = Graph::deserialize(g->serialize(fp::hashBytes("k")), key);
    REQUIRE(back);
    CHECK(back->meta().files == g->meta().files);
    CHECK(std::ranges::count_if(back->actions(), [](const Action& a) { return a.unity; }) ==
          static_cast<std::ptrdiff_t>(unityActions));
}

TEST_CASE("unityChunks: bounded, complete, and stable when a file is added") {
    std::vector<std::string> paths;
    for (int i = 0; i < 200; ++i) paths.push_back(std::format("src/file{:03}.cpp", i));
    const auto chunks = unityChunks(paths, 8);
    std::size_t total = 0;
    for (auto n : chunks) {
        CHECK(n >= 1);
        CHECK(n <= 16);
        total += n;
    }
    CHECK(total == paths.size());
    CHECK(chunks.size() > 200 / 16);
    // Adding one file changes at most two chunks (the one it joins, maybe a split).
    auto more = paths;
    more.insert(more.begin() + 100, "src/file099b.cpp");
    const auto after = unityChunks(more, 8);
    auto groups = [](const std::vector<std::string>& p, const std::vector<std::size_t>& c) {
        std::vector<std::vector<std::string>> out;
        std::size_t at = 0;
        for (auto n : c) {
            out.emplace_back(p.begin() + static_cast<std::ptrdiff_t>(at), p.begin() + static_cast<std::ptrdiff_t>(at + n));
            at += n;
        }
        return out;
    };
    const auto before = groups(paths, chunks), now = groups(more, after);
    std::size_t changed = 0;
    for (const auto& gr : now)
        if (std::ranges::find(before, gr) == before.end()) ++changed;
    CHECK(changed <= 2);
    CHECK(unityChunks({}, 8).empty());
}

TEST_CASE("plan: isolated unity members compile on their own") {
    auto tc = fakeGcc();
    auto pm = pchUnityModel(*tc, true);
    for (const auto& t : pm.targets)
        for (const auto& src : t.sources)
            if (src.relPath != "src/alone.cpp" && src.language == toolchain::Language::Cxx && t.name == "core")
                pm.unityIsolated.insert(src.path);
    auto g = plan(pm, *tc);
    REQUIRE(g);
    CHECK(std::ranges::none_of(g->actions(), [](const Action& a) { return a.unity; }));
    for (const char* f : {"CXX src/a.cpp", "CXX src/b.cpp", "CXX src/c.cpp", "CXX src/d.cpp", "CXX src/e.cpp"})
        CHECK(findAction(*g, f));
}

TEST_CASE("plan: isolating a source leaves the other unity chunks alone") {
    auto tc = fakeGcc();
    auto pm = pchUnityModel(*tc, true);
    pm.targets[0].sources.clear();
    for (int i = 0; i < 40; ++i) {
        const std::string rel = std::format("src/f{:02}.cpp", i);
        pm.targets[0].sources.push_back({pm.root.generic_string() + "/" + rel, rel, toolchain::Language::Cxx});
    }
    pm.config.unityBatch = 4;
    const auto chunksOf = [&] {
        auto g = plan(pm, *tc);
        REQUIRE(g);
        std::set<std::string> out;
        for (const auto& [path, content] : g->meta().files)
            if (path.find("/unity/") != std::string::npos) out.insert(content);
        return out;
    };
    const auto before = chunksOf();
    CHECK(before.size() > 4);
    for (const auto& src : std::vector(pm.targets[0].sources)) {
        pm.unityIsolated = {src.path};
        std::size_t changed = 0;
        for (const auto& c : chunksOf()) changed += before.contains(c) ? 0 : 1;
        CHECK(changed <= 1);
    }
}

TEST_CASE("plan: targets with the same sources and settings share unity chunks") {
    auto tc = fakeGcc();
    auto pm = pchUnityModel(*tc, true);
    pm.targets[1].sources = pm.targets[0].sources;
    pm.targets[1].compile = pm.targets[0].compile;
    const auto compiles = [](const Graph& g) {
        return std::ranges::count_if(g.actions(), [](const Action& a) { return a.kind == ActionKind::Compile; });
    };
    auto shared = plan(pm, *tc);
    REQUIRE(shared);
    pm.targets[1].compile.defines.push_back("OTHER");
    auto separate = plan(pm, *tc);
    REQUIRE(separate);
    CHECK(compiles(*separate) == 2 * compiles(*shared));
    // Every chunk file that is written is compiled.
    std::size_t files = 0;
    for (const auto& [path, content] : shared->meta().files) files += path.find("/unity/") != std::string::npos;
    CHECK(files == static_cast<std::size_t>(std::ranges::count_if(shared->actions(), [](const Action& a) { return a.unity; })));
}

TEST_CASE("plan: an object library's objects go into every target that lists it, and only there") {
    auto tc = fakeGcc();
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "object-library";
    fs::remove_all(root);
    fs::create_directories(root);
    for (const char* f : {"z.cpp", "one.cpp", "two.cpp", "app.cpp"}) std::ofstream(root / f) << "int x;\n";
    diag::Diagnostics d;
    auto m = manifest::parse(R"(format = 1
[project]
name = "o"
[target.z]
type = "static"
sources = ["z.cpp"]
[target.one]
type = "object"
sources = ["one.cpp"]
deps = ["z"]
[target.two]
type = "object"
sources = ["two.cpp"]
public_deps = ["one"]
[target.both]
type = "shared"
deps = ["one", "two"]
[target.pack]
type = "static"
deps = ["two"]
[target.app]
type = "executable"
sources = ["app.cpp"]
deps = ["pack"]
)", "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    auto pm = model::buildModel(*m, *tc, "debug", d);
    REQUIRE(pm);
    auto g = plan(*pm, *tc);
    REQUIRE(g);
    auto inputs = [&](std::string_view action) {
        std::vector<std::string> names;
        for (auto i : find(*g, action).inputs) {
            const std::string name = fs::path(g->artifact(i).path).filename().string();
            names.push_back(name.substr(name.find('_') + 1));  // objects are named <hash>_<source>
        }
        return names;
    };
    using Names = std::vector<std::string>;
    CHECK(inputs("LINK out/debug/bin/libboth.so") == Names{"one.o", "two.o", "libz.a"});
    CHECK(inputs("LIB out/debug/lib/libpack.a") == Names{"two.o"});
    CHECK(inputs("LINK out/debug/bin/app") == Names{"app.o", "libpack.a", "libz.a"});
    for (const auto& a : g->actions()) CHECK_FALSE(a.description == "LIB out/debug/lib/libone.a");
    fp::Hash256 key;
    CHECK(Graph::deserialize(g->serialize(key), key));
}

TEST_CASE("shared functions: the list file") {
    // What the patched compiler computes for this name (tools/clang-fork/patches).
    CHECK(graph::functionHash("_Z1fIiET_S0_") == 0x629dee78e7901286u);
    graph::FunctionsByObject f{{"obj/a/1_x.o", {1, 0xffffffffffffffffu, 3, 4, 5, 6, 7}}, {"obj/a/2_y.o", {}}};
    CHECK(graph::parseFunctions("# a comment\n" + graph::serializeFunctions(f)) == f);
    CHECK(graph::parseFunctions(" 0000000000000001\nobj/x.o\n nonsense\n").at("obj/x.o").empty());
}
