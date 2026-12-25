#include "catch_amalgamated.hpp"

#include <cmakeplus/manifest/manifest.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/profile/profile.hpp>

#include <filesystem>
#include <map>
#include <fstream>

using namespace cmakeplus;
namespace fs = std::filesystem;

namespace {

// core (static, 2 sources) <- app (executable, 1 source).
graph::Graph smallGraph() {
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "profile";
    fs::remove_all(root);
    for (const char* f : {"src/a.cpp", "src/b.cpp", "app/main.cpp"}) {
        fs::create_directories((root / f).parent_path());
        std::ofstream(root / f) << "int x;\n";
    }
    diag::Diagnostics d;
    auto m = manifest::parse(R"(format = 1
[project]
name = "prof"
[target.core]
type = "static"
sources = ["src/*.cpp"]
[target.app]
type = "executable"
sources = ["app/*.cpp"]
deps = ["core"]
)", "cmakeplus.toml", d);
    REQUIRE(m);
    m->dir = root;
    toolchain::GccInstall gi;
    gi.cc = "/usr/bin/gcc";
    gi.cxx = "/usr/bin/g++";
    gi.ar = "/usr/bin/ar";
    auto tc = toolchain::makeGcc(gi);
    auto pm = model::buildModel(*m, *tc, "debug", d);
    REQUIRE(pm);
    auto g = graph::plan(*pm, *tc);
    REQUIRE(g);
    return std::move(*g);
}

std::string rel(const graph::Graph& g, std::string_view descriptionPrefix) {
    for (const auto& a : g.actions())
        if (a.description.starts_with(descriptionPrefix)) {
            const std::string& p = g.artifact(a.outputs.front()).path;
            return p.substr(g.meta().root.size() + 1);
        }
    FAIL("no action " << descriptionPrefix);
    return {};
}

std::string logLine(std::uint64_t start, std::uint64_t end, const std::string& out) {
    return std::format("{}\t{}\t0\t{}\tdeadbeef\n", start, end, out);
}

}  // namespace

TEST_CASE("profile: .ninja_log parsing") {
    const std::string log = "# ninja log v6\n" + logLine(0, 10, "a.o") + "bad line\n" + logLine(5, 3, "neg.o") +
                            logLine(10, 30, "lib.a") + "1\t2\t3\tpartial";
    const auto e = profile::parseNinjaLog(log);
    REQUIRE(e.size() == 2);
    CHECK(e[0].output == "a.o");
    CHECK(e[1].startMs == 10);
    CHECK(e[1].endMs == 30);
    CHECK(profile::parseNinjaLog("# ninja log v4\n" + logLine(0, 1, "x")).empty());
    CHECK(profile::parseNinjaLog("").empty());
}

TEST_CASE("profile: the last run, by offset or by end times") {
    const std::string first = "# ninja log v6\n" + logLine(0, 10, "a.o") + logLine(0, 20, "b.o") + logLine(20, 40, "app");
    const std::string log = first + logLine(0, 12, "a.o") + logLine(12, 30, "app");
    // By offset.
    auto run = profile::lastRun(log, first.size());
    REQUIRE(run.size() == 2);
    CHECK(run[0].output == "a.o");
    CHECK(run[1].output == "app");
    // Without an offset: the trailing records whose end times do not decrease.
    run = profile::lastRun(log);
    REQUIRE(run.size() == 2);
    CHECK(run[0].endMs == 12);
    // An offset that is not at a line start falls back to the heuristic.
    CHECK(profile::lastRun(log, first.size() - 3).size() == 2);
    // Latest record per output, in log order.
    const auto latest = profile::latestPerOutput(profile::parseNinjaLog(log));
    REQUIRE(latest.size() == 3);
    CHECK(latest[0].output == "b.o");
    CHECK(latest[1].output == "a.o");
    CHECK(latest[1].endMs == 12);
    CHECK(latest[2].output == "app");
}

TEST_CASE("profile: steps, lanes, critical path, trace and report") {
    const auto g = smallGraph();
    const std::string a = rel(g, "CXX src/a.cpp"), b = rel(g, "CXX src/b.cpp"), m = rel(g, "CXX app/main.cpp");
    const std::string lib = rel(g, "LIB"), exe = rel(g, "LINK");
    const std::string log = "# ninja log v6\n" + logLine(0, 100, a) + logLine(0, 300, b) + logLine(0, 50, m) +
                            logLine(300, 320, lib) + logLine(320, 400, exe) + logLine(0, 1, "not/in/graph.o");
    const auto steps = profile::stepsOf(g, profile::parseNinjaLog(log));
    REQUIRE(steps.size() == 5);
    // Three compiles started together: three lanes; the archive reuses lane 0.
    CHECK(steps[0].lane == 0);
    CHECK(steps[1].lane == 1);
    CHECK(steps[2].lane == 2);
    CHECK(steps[3].lane == 0);

    const auto cp = profile::criticalPath(g, steps);
    CHECK(cp.totalMs == 400);  // b (300) -> lib (20) -> link (80)
    REQUIRE(cp.chain.size() == 3);
    CHECK(g.action(cp.chain[0]).description == "CXX src/b.cpp");
    CHECK(g.action(cp.chain[2]).description.starts_with("LINK"));

    const std::string trace = profile::chromeTrace(g, steps);
    CHECK(trace.starts_with("{\"displayTimeUnit\""));
    CHECK(trace.find("\"name\": \"CXX src/b.cpp\", \"cat\": \"compile\", \"ph\": \"X\", \"ts\": 0, \"dur\": 300000") != std::string::npos);
    CHECK(trace.find("\"target\": \"core\"") != std::string::npos);
    CHECK(trace.ends_with("]}\n"));

    const std::string r = profile::report(g, steps, steps, {});
    CHECK(r.find("Last build: 5 steps in 400 ms (work 550 ms, parallelism 1.4x)") != std::string::npos);
    CHECK(r.find("     300 ms  CXX src/b.cpp  [core]") != std::string::npos);
    CHECK(r.find("Critical path of a full build") != std::string::npos);
    CHECK(r.find("420 ms  core  (400 ms compile, 20 ms other)") != std::string::npos);
    CHECK(profile::report(g, {}, {}, {}).starts_with("No timings yet"));

    // Flame graph: a root frame for all steps, a frame per target, then the
    // source's folders and file; widths are microseconds of step time.
    auto kid = [](const std::vector<profile::FlameFrame>& f, std::size_t parent, std::string_view name) -> std::size_t {
        for (auto k : f[parent].children)
            if (f[k].name == name) return k;
        return 0;
    };
    const auto tree = profile::flameGraphTree(g, steps, steps);
    REQUIRE(!tree.empty());
    CHECK(tree[0].name == "all steps");
    CHECK(tree[0].us == 550000);
    CHECK(tree[0].steps == 5);
    const auto core = kid(tree, 0, "core");
    REQUIRE(core != 0);
    CHECK(tree[core].us == 420000);
    CHECK(tree[tree[0].children.front()].us >= tree[tree[0].children.back()].us);  // widest first
    const auto bFile = kid(tree, kid(tree, core, "src"), "b.cpp");
    REQUIRE(bFile != 0);
    CHECK(tree[bFile].us == 300000);
    CHECK(tree[bFile].detail == "CXX src/b.cpp | ran in the last build");
    const std::vector<profile::Step> one(steps.begin(), steps.begin() + 1);
    bool upToDate = false;
    for (const auto& f : profile::flameGraphTree(g, steps, one)) upToDate |= f.detail.ends_with("up to date in the last build");
    CHECK(upToDate);
    // The file: Flamegrapher's format, version 1, zstd-compressed.
    const std::string file = profile::flameGraphFile(g, steps, steps);
    CHECK(file.starts_with(std::string("FLMG\x01\x01", 6)));

    // Cache status: by output path (absolute or relative to the root).
    auto cached = steps;
    profile::applyCacheStatus(g, cached, "H " + g.artifact(g.action(cached[0].action).outputs.front()).path + "\nS nowhere.o\n");
    CHECK(cached[0].cache == 'H');
    CHECK(cached[1].cache == 0);
    CHECK(profile::report(g, cached, cached, {}).find("cache: 1 step restored") != std::string::npos);
    CHECK(profile::chromeTrace(g, cached).find("\"cache\": \"restored from the cache\"") != std::string::npos);
    bool restored = false;
    for (const auto& f : profile::flameGraphTree(g, cached, cached)) restored |= f.detail.find("(restored from the cache)") != std::string::npos;
    CHECK(restored);
    CHECK(profile::cacheStatusText(0).empty());

    // -ftime-trace: includes stack above the traced compile's file frame,
    // scaled to its step (trace 600 ms, step 300 ms: half), plus codegen.
    profile::CompileTrace t;
    t.totalUs = 600'000;
    t.backendUs = 100'000;
    t.includes = {{"/usr/include/c++/13/vector", 200'000, -1}, {"/usr/include/c++/13/bits/stl_vector.h", 120'000, 0},
                  {g.meta().root + "/src/b.h", 40'000, -1}};
    const auto bStep = std::ranges::find_if(steps, [&](const profile::Step& st) { return g.action(st.action).description == "CXX src/b.cpp"; });
    REQUIRE(bStep != steps.end());
    const std::map<std::uint32_t, profile::CompileTrace> traces{{bStep->action.v, t}};
    const auto traced = profile::flameGraphTree(g, steps, steps, traces);
    const auto tb = kid(traced, kid(traced, kid(traced, 0, "core"), "src"), "b.cpp");
    REQUIRE(tb != 0);
    const auto vec = kid(traced, tb, "c++/13/vector");
    REQUIRE(vec != 0);
    CHECK(traced[vec].us == 100000);
    CHECK(traced[vec].category == "header");
    CHECK(traced[vec].detail == "/usr/include/c++/13/vector");
    const auto stl = kid(traced, vec, "c++/13/bits/stl_vector.h");
    REQUIRE(stl != 0);
    CHECK(traced[stl].us == 60000);
    CHECK(kid(traced, tb, "src/b.h") != 0);
    const auto cg = kid(traced, tb, "(codegen)");
    REQUIRE(cg != 0);
    CHECK(traced[cg].category == "codegen");
    CHECK(traced[cg].us == 50000);

    CHECK(profile::formatDuration(999) == "999 ms");
    CHECK(profile::formatDuration(1234) == "1.23 s");
    CHECK(profile::formatDuration(125'000) == "2m05s");
}

TEST_CASE("profile: Clang -ftime-trace files") {
    // Shape of clang 18 output: includes nest by time, "Total ..." rows are sums.
    const std::string json = R"({"traceEvents":[
      {"pid":1,"tid":1,"ph":"X","ts":100,"dur":5000,"name":"Source","args":{"detail":"/usr/lib/llvm/bin/../include/c++/v1/vector"}},
      {"pid":1,"tid":1,"ph":"X","ts":200,"dur":3000,"name":"Source","args":{"detail":"/usr/include/c++/v1/__config"}},
      {"pid":1,"tid":1,"ph":"X","ts":3300,"dur":1000,"name":"Source","args":{"detail":"/usr/include/c++/v1/__memory"}},
      {"pid":1,"tid":1,"ph":"X","ts":6000,"dur":700,"name":"Source","args":{"detail":"/p/src/a.h"}},
      {"pid":1,"tid":1,"ph":"X","ts":50,"dur":8000,"name":"Frontend"},
      {"pid":1,"tid":1,"ph":"X","ts":8100,"dur":1500,"name":"Backend"},
      {"pid":1,"tid":1,"ph":"X","ts":10,"dur":9800,"name":"ExecuteCompiler"},
      {"pid":1,"tid":2,"ph":"X","ts":0,"dur":99999,"name":"Total Frontend","args":{"count":1}},
      {"cat":"","pid":1,"tid":1,"ts":0,"ph":"M","name":"process_name","args":{"name":"clang"}}
    ],"beginningOfTime":1})";
    const auto t = profile::parseTimeTrace(json);
    REQUIRE(t);
    CHECK(t->totalUs == 9800);
    CHECK(t->frontendUs == 8000);
    CHECK(t->backendUs == 1500);
    REQUIRE(t->includes.size() == 4);
    CHECK(t->includes[0].path == "/usr/lib/llvm/include/c++/v1/vector");
    CHECK(t->includes[0].parent == -1);
    CHECK(t->includes[1].parent == 0);
    CHECK(t->includes[2].parent == 0);
    CHECK(t->includes[3].parent == -1);
    CHECK(t->includes[3].us == 700);
    CHECK_FALSE(profile::parseTimeTrace("{}"));
    CHECK_FALSE(profile::parseTimeTrace("not json"));
    CHECK_FALSE(profile::parseTimeTrace(R"({"traceEvents":[{"ph":"X","name":"Source","dur":1}]})"));

    CHECK(profile::headerLabel("/p/src/a.h", "/p") == "src/a.h");
    CHECK(profile::headerLabel("/usr/include/c++/13/vector", "/p") == "c++/13/vector");
    CHECK(profile::headerLabel("/opt/x.h", "/p") == "/opt/x.h");

    std::map<std::uint32_t, profile::CompileTrace> traces{{1, *t}, {2, *t}};
    traces[2].includes.resize(1);
    const auto costs = profile::headerCosts(traces);
    REQUIRE(costs.size() == 4);
    CHECK(costs[0].path == "/usr/lib/llvm/include/c++/v1/vector");
    CHECK(costs[0].us == 10000);
    CHECK(costs[0].compiles == 2);
    CHECK(costs[3].path == "/p/src/a.h");
    const auto text = profile::headerReport(costs, 2, 19600, "/p", 3);
    CHECK(text.find("Most expensive headers (2 traced compiles, 19 ms compiling") != std::string::npos);
    CHECK(text.find("10 ms         2     5.0 ms  c++/v1/vector") != std::string::npos);
    CHECK(text.find("src/a.h") == std::string::npos);  // --top 3

    // The trace file sits next to the object, for -ftime-trace compiles only.
    const auto g = smallGraph();
    for (const auto& a : g.actions())
        if (a.kind == graph::ActionKind::Compile) CHECK(profile::timeTracePath(g, a).empty());
}

TEST_CASE("profile: template costs and include edges (Doc 19 P9)") {
    const std::string json = R"({"traceEvents":[
      {"ph":"X","ts":0,"dur":100000,"name":"ExecuteCompiler"},
      {"ph":"X","ts":100,"dur":6000,"name":"Source","args":{"detail":"/p/a.h"}},
      {"ph":"X","ts":200,"dur":5000,"name":"Source","args":{"detail":"/usr/include/c++/13/chrono"}},
      {"ph":"X","ts":7000,"dur":1000,"name":"Source","args":{"detail":"/usr/include/c++/13/chrono"}},
      {"ph":"X","ts":10000,"dur":3000,"name":"InstantiateClass","args":{"detail":"std::vector<int>"}},
      {"ph":"X","ts":10500,"dur":1000,"name":"InstantiateFunction","args":{"detail":"std::vector<int>::push_back"}},
      {"ph":"X","ts":20000,"dur":2000,"name":"InstantiateFunction","args":{"detail":"std::format<int>"}},
      {"ph":"X","ts":30000,"dur":500,"name":"InstantiateClass","args":{"detail":"std::vector<char>"}}
    ]})";
    const auto t = profile::parseTimeTrace(json);
    REQUIRE(t);
    REQUIRE(t->instantiations.size() == 3);  // push_back is inside vector<int>
    CHECK(t->instantiations[0].name == "std::vector<int>");
    CHECK(t->instantiations[0].us == 3000);

    std::map<std::uint32_t, profile::CompileTrace> traces{{1, *t}, {2, *t}};
    const auto fam = profile::templateCosts(traces, true);
    REQUIRE(fam.size() == 2);
    CHECK(fam[0].name == "std::vector");
    CHECK(fam[0].us == 7000);
    CHECK(fam[0].compiles == 2);
    const auto each = profile::templateCosts(traces, false);
    CHECK(each[0].name == "std::vector<int>");
    const auto text = profile::templateReport(fam, each, 200000, 5);
    CHECK(text.find("Most expensive templates (11 ms instantiating, 5% of compiling)") != std::string::npos);

    // chrono: 10 ms in all, 83% of it through a.h.
    const auto costs = profile::headerCosts(traces);
    const auto chrono = std::ranges::find_if(costs, [](const auto& c) { return c.path.ends_with("chrono"); });
    REQUIRE(chrono != costs.end());
    CHECK(chrono->via == "/p/a.h");
    CHECK(chrono->viaUs == 10000);
    CHECK(profile::headerReport(costs, 2, 200000, "/p", 5).find("(83% via a.h)") != std::string::npos);
}

TEST_CASE("profile: templates that can be instantiated once (Doc 19 P9)") {
    auto trace = [](std::vector<profile::CompileTrace::FunctionInstantiation> f) {
        profile::CompileTrace t;
        t.functions = std::move(f);
        return t;
    };
    std::map<std::uint32_t, profile::CompileTrace> traces;
    traces[1] = trace({{"g::M<float>::invert", 5000, -1},
                       {"std::sort<g::V *>", 2000, 0},                   // inside invert
                       {"std::vector<g::V>::push_back", 1000, 1},        // also inside invert
                       {"std::vector<g::V>::insert<g::V *, void>", 900, -1},  // a member template: not part of the class
                       {"std::vector<int>::push_back", 800, -1},         // no project type
                       {"std::vector<(lambda at a.cpp:1:2)>::push_back", 700, -1},
                       {"std::_Rb_tree<g::V>::find", 650, -1},           // a libstdc++ internal
                       {"g::sum<int>", 600, -1},
                       {"g::hidden<int>", 500, -1},                      // no symbol: internal or inlined
                       {"g::M<int>::operator->", 400, -1},
                       {"g::M<int>::operator=<char>", 300, -1}});
    traces[2] = trace({{"g::M<float>::M", 100, -1}, {"std::vector<g::V>::push_back", 50, -1}});
    const std::map<std::uint32_t, std::vector<std::string>> symbols{
        {1, {"int g::sum<int>(std::vector<int, std::allocator<int> > const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >)",
             "g::V* g::sum<g::V>(g::V*)", "g::M<float>::invert()", "void std::sort<g::V*>(g::V*, g::V*)"}}};
    const auto uses = profile::templateUses(traces, symbols);
    std::vector<std::string> decls;
    for (const auto& u : uses) decls.push_back(u.decl);
    CHECK(decls == std::vector<std::string>{"class g::M<float>", "class g::M<int>", "g::V* g::sum<g::V>(g::V*)",
                                            "int g::sum<int>(std::vector<int> const&, std::string)", "class std::vector<g::V>"});
    CHECK(uses[0].us == std::map<std::uint32_t, std::uint64_t>{{1, 5000}, {2, 100}});
    CHECK(uses[2].us.at(1) == 300);  // the two sum<> share its time

    CHECK(profile::externTemplates("extern template class g::M<float>;\nextern  int x;\nextern template int f<int>( int );") ==
          std::vector<std::string>{"templateclassg::M<float>", "templateintf<int>(int)"});
}

TEST_CASE("profile: adding lines to a header") {
    const std::string mark = "// here:";
    CHECK(profile::addToHeader("#pragma once\nint a;", mark, "x;\n") == "#pragma once\nint a;\n\n// here:\nx;\n");
    const std::string guarded = "// (c)\n#ifndef A_H\n#define A_H\nint a;\n#endif  // A_H\n";
    const auto once = profile::addToHeader(guarded, mark, "x;\n");
    CHECK(once == "// (c)\n#ifndef A_H\n#define A_H\nint a;\n\n// here:\nx;\n\n#endif  // A_H\n");
    CHECK(profile::addToHeader(*once, mark, "y;\n") == "// (c)\n#ifndef A_H\n#define A_H\nint a;\n\n// here:\ny;\nx;\n\n#endif  // A_H\n");
    CHECK(profile::addToHeader("#pragma once\r\nint a;\r\n", mark, "x;\n") == "#pragma once\r\nint a;\r\n\r\n// here:\r\nx;\r\n");
    // No guard, or code after it.
    CHECK_FALSE(profile::addToHeader("int a;\n", mark, "x;\n"));
    CHECK_FALSE(profile::addToHeader("", mark, "x;\n"));
    CHECK_FALSE(profile::addToHeader("#ifndef A_H\n#define A_H\n#endif\nint a;\n", mark, "x;\n"));
}

TEST_CASE("profile: which probe lines Clang's errors come from") {
    using Lines = std::vector<std::size_t>;
    const std::string inst = "In file included from /o/probe.cpp:1:\n/usr/include/v.h:5:1: error: no copy\n"
                             "/o/probe.cpp:3:7: note: in instantiation of 'std::vector<H>' requested here\n";
    CHECK(profile::probeErrorLines(inst, "probe.cpp") == Lines{3});
    CHECK(profile::probeErrorLines(inst + "/usr/include/v.h:9:1: error: no copy\n", "probe.cpp") == Lines{3});  // same origin
    CHECK(profile::probeErrorLines("C:\\o\\probe.cpp(4,2): error: unknown type\n1 error generated.\n", "probe.cpp") == Lines{4});
    CHECK(profile::probeErrorLines("", "probe.cpp") == Lines{});
    CHECK_FALSE(profile::probeErrorLines("/p/a.h:2:1: error: unknown type name 'X'\n", "probe.cpp"));  // the header itself
    CHECK_FALSE(profile::probeErrorLines("/o/probe.cpp:1:10: fatal error: 'a.h' file not found\n", "probe.cpp"));
}

TEST_CASE("profile: direct <...> includes") {
    const auto inc = profile::angleIncludes(
        "#include <vector>\n"
        "  #  include\t<fmt/core.h> // trailing\n"
        "#include \"local.h\"\n"
        "// #include <commented>\n"
        "/* #include <block>\n"
        "   #include <still-block> */ #include <after-block>\n"
        "#include <>\n"
        "#include <unterminated\n"
        "#includex <nope>\n"
        "#define X <y>\n"
        "#include <map>");
    CHECK(inc == std::vector<std::string>{"vector", "fmt/core.h", "after-block", "map"});
    CHECK(profile::angleIncludes("").empty());
}

TEST_CASE("profile: PCH suggestions per target") {
    const auto g = smallGraph();
    std::map<std::string, std::vector<std::string>> inc;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile) continue;
        const std::string& src = g.artifact(a.inputs.front()).path;
        if (src.ends_with("/a.cpp")) inc[src] = {"vector", "string", "core/own.h", "vector"};
        if (src.ends_with("/b.cpp")) inc[src] = {"vector", "map"};
        if (src.ends_with("/main.cpp")) inc[src] = {"iostream"};
    }
    auto own = [](std::uint32_t, const std::string& h) { return h.starts_with("core/"); };
    const auto s = profile::suggestPch(g, inc, {}, own, 2);
    REQUIRE(s.size() == 1);  // app has one source: below minSources
    CHECK(s[0].target == "core");
    CHECK(s[0].sources == 2);
    CHECK_FALSE(s[0].hasPch);
    REQUIRE(s[0].headers.size() == 3);  // vector 2/2, then map and string 1/2; core/own.h is the project's
    CHECK(s[0].headers[0].header == "vector");
    CHECK(s[0].headers[0].users == 2);
    const std::string r = profile::pchReport(s, 10);
    CHECK(r.find("core: 2 C++ files") != std::string::npos);
    CHECK(r.find("    #include <vector>\n") != std::string::npos);
    CHECK(r.find("own.h") == std::string::npos);
    CHECK(profile::pchReport({}, 10).starts_with("No PCH candidates"));
    CHECK(profile::suggestPch(g, inc, {}, own, 3).empty());

    // With -ftime-trace: ranked by measured parse time; a header nested in
    // another match counts once (its outermost include).
    std::map<std::uint32_t, profile::CompileTrace> traces;
    for (std::uint32_t id = 0; id < g.actions().size(); ++id) {
        const auto& a = g.actions()[id];
        if (a.kind != graph::ActionKind::Compile || !g.artifact(a.inputs.front()).path.ends_with("/a.cpp")) continue;
        profile::CompileTrace t;
        t.totalUs = 900'000;
        t.includes = {{"/usr/include/c++/13/vector", 100'000, -1}, {"/usr/include/c++/13/string", 400'000, -1},
                      {"/usr/include/c++/13/bits/string", 50'000, 1}, {"/usr/include/c++/13/string", 1'000, 1}};
        traces[id] = t;
    }
    const auto m = profile::suggestPch(g, inc, {}, own, 2, traces);
    REQUIRE(m.size() == 1);
    REQUIRE(m[0].headers.size() == 3);
    CHECK(m[0].headers[0].header == "string");
    CHECK(m[0].headers[0].us == 400'000);
    CHECK(m[0].headers[1].header == "vector");
    CHECK(profile::pchReport(m, 10).find("<string>  (400 ms parsing, -ftime-trace)") != std::string::npos);
}

TEST_CASE("profile: -ftime-trace with async Source events (Clang 20+)") {
    // Includes as "b"/"e" pairs sharing one id; the detail is on the begin.
    const std::string json = R"({"traceEvents":[
      {"pid":1,"tid":1,"ph":"X","ts":10,"dur":9000,"name":"ExecuteCompiler"},
      {"pid":1,"tid":1,"ph":"X","ts":8000,"dur":500,"name":"Backend"},
      {"pid":1,"tid":1,"ph":"b","id":0,"cat":"Source","ts":100,"name":"Source","args":{"detail":"/usr/include/c++/v1/vector"}},
      {"pid":1,"tid":1,"ph":"b","id":0,"cat":"Source","ts":200,"name":"Source","args":{"detail":"/usr/include/c++/v1/__config"}},
      {"pid":1,"tid":1,"ph":"e","id":0,"cat":"Source","ts":3200,"name":"Source"},
      {"pid":1,"tid":1,"ph":"e","id":0,"cat":"Source","ts":5100,"name":"Source"},
      {"pid":1,"tid":1,"ph":"b","id":0,"cat":"Source","ts":5100,"name":"Source","args":{"detail":"/p/src/a.h"}},
      {"pid":1,"tid":1,"ph":"e","id":0,"cat":"Source","ts":5600,"name":"Source"}
    ]})";
    const auto t = profile::parseTimeTrace(json);
    REQUIRE(t);
    CHECK(t->totalUs == 9000);
    CHECK(t->backendUs == 500);
    REQUIRE(t->includes.size() == 3);
    CHECK(t->includes[0].path == "/usr/include/c++/v1/vector");
    CHECK(t->includes[0].us == 5000);
    CHECK(t->includes[0].parent == -1);
    CHECK(t->includes[1].us == 3000);
    CHECK(t->includes[1].parent == 0);
    CHECK(t->includes[2].path == "/p/src/a.h");
    CHECK(t->includes[2].parent == -1);
}
