#include "catch_amalgamated.hpp"

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/graph/graph.hpp>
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
