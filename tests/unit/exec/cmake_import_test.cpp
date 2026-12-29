// `wind import cmake` (Doc 10 §10.12) on File API models built in memory.
#include "catch_amalgamated.hpp"

#include <windhover/export/cmake_import.hpp>

#include <filesystem>
#include <fstream>

using namespace windhover;
namespace fs = std::filesystem;
namespace fa = pkg::fileapi;

namespace {

void touch(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "\n";
}

fa::Item own(std::string v, std::string command = "target_include_directories") {
    return {std::move(v), {std::move(command), "CMakeLists.txt", 1}, false};
}
fa::Item inherited(std::string v) { return {std::move(v), {"target_link_libraries", "CMakeLists.txt", 9}, false}; }

fa::Target target(std::string name, std::string type, std::vector<std::string> sources) {
    fa::Target t;
    t.id = name + "::@1";
    t.name = std::move(name);
    t.type = std::move(type);
    fa::CompileGroup g;
    g.language = "CXX";
    g.standard = "20";
    for (auto& s : sources) {
        g.sources.push_back(t.sources.size());
        t.sources.push_back({std::move(s), false, 0});
    }
    t.compileGroups.push_back(std::move(g));
    return t;
}

}  // namespace

TEST_CASE("import cmake: target names") {
    CHECK(exporter::windhoverTargetName("core") == "core");
    CHECK(exporter::windhoverTargetName("my.lib") == "my_lib");
    CHECK(exporter::windhoverTargetName("3d") == "t_3d");
}

TEST_CASE("import cmake: sources collapse to globs only when exact") {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / "import-globs";
    fs::remove_all(root);
    for (const char* f : {"a/x.cpp", "a/y.cpp", "a/sub/z.cpp", "b/p.cpp", "b/q.cpp", "b/extra.cpp", "c/one.cpp"})
        touch(root / f);

    // Everything under a/ (two folders): one recursive glob.
    CHECK(exporter::collapseToGlobs(root, {"a/x.cpp", "a/y.cpp", "a/sub/z.cpp"}) ==
          std::vector<std::string>{"a/**/*.cpp"});
    // a/*.cpp alone is exact; a/sub/z.cpp is not part of the list.
    CHECK(exporter::collapseToGlobs(root, {"a/y.cpp", "a/x.cpp"}) == std::vector<std::string>{"a/*.cpp"});
    // b/extra.cpp exists but is not compiled: no glob for b.
    CHECK(exporter::collapseToGlobs(root, {"b/p.cpp", "b/q.cpp"}) == std::vector<std::string>{"b/p.cpp", "b/q.cpp"});
    // One file stays a file.
    CHECK(exporter::collapseToGlobs(root, {"c/one.cpp"}) == std::vector<std::string>{"c/one.cpp"});
}

TEST_CASE("import cmake: usage requirements become public or private") {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / "import-model";
    fs::remove_all(root);
    for (const char* f : {"core/a.cpp", "core/b.cpp", "mid/m.cpp", "app/main.cpp", "t/t.cpp"}) touch(root / f);

    fa::Codemodel cm;
    cm.sourceDir = root;
    cm.buildDir = root / "build";
    cm.projectName = "Demo";
    cm.cache["CMAKE_CXX_FLAGS_DEBUG"] = "-g -O1";
    for (const char* cfgName : {"Debug", "Release"}) {
        fa::Configuration c;
        c.name = cfgName;
        // core: public include, private define, a Debug-only define, -Wall.
        auto core = target("core", "STATIC_LIBRARY", {"core/a.cpp", "core/b.cpp"});
        core.compileGroups[0].includes = {own((root / "core/include").generic_string())};
        core.compileGroups[0].defines = {own("CORE_BUILDING", "target_compile_definitions"),
                                         {"ADDED", {}, false}, {"CMAKE_INTDIR=\"x\"", {}, false}};  // add_definitions; CMake's own
        if (std::string(cfgName) == "Debug")
            core.compileGroups[0].defines.push_back(own("CORE_DEBUG", "target_compile_definitions"));
        core.compileGroups[0].fragments = {{"-g -O1 -fno-rtti -DFROM_FLAGS=1", {}, false}, own("-Wall", "target_compile_options")};
        core.artifacts = {std::string(cfgName) + "/libcore.a"};
        // mid: shared, links core and passes it on.
        auto mid = target("mid", "SHARED_LIBRARY", {"mid/m.cpp"});
        mid.dependencies = {"core::@1"};
        mid.compileGroups[0].includes = {inherited((root / "core/include").generic_string())};
        mid.compileGroups[0].defines = {{"MID_BUILDING", {}, false}, {"CMAKE_INTDIR=\"x\"", {}, false}};  // DEFINE_SYMBOL; CMake's own
        mid.artifacts = {std::string(cfgName) + "/libmid.so"};
        // app: links mid only, sees core's include through it, plus an
        // include of an INTERFACE target the File API does not list.
        auto app = target("app", "EXECUTABLE", {"app/main.cpp"});
        app.dependencies = {"mid::@1", "core::@1"};
        app.compileGroups[0].includes = {inherited((root / "core/include").generic_string()),
                                         inherited((root / "iface").generic_string())};
        app.link = {{std::string(cfgName) + "/libmid.so.1.2", "libraries", {}},
                    {std::string(cfgName) + "/libcore.a", "libraries", {}},
                    {"-lm", "libraries", {}}};
        app.artifacts = {std::string(cfgName) + "/app"};
        auto t = target("unit", "EXECUTABLE", {"t/t.cpp"});
        t.dependencies = {"core::@1"};
        t.artifacts = {std::string(cfgName) + "/unit"};
        fa::Target docs;
        docs.id = "docs::@1";
        docs.name = "docs";
        docs.type = "UTILITY";
        c.targets = {app, core, docs, mid, t};
        cm.configurations.push_back(std::move(c));
    }
    exporter::CmakeImportOptions opts;
    opts.tests.push_back({"unit", "unit", {(root / "t/data").generic_string()}, {"fast"}, 30, {"ENVIRONMENT"}, (root / "t").generic_string()});

    const auto r = exporter::importCmake(cm, opts);
    const std::string& toml = r.toml;
    INFO(toml);
    CHECK(r.targets == 4);
    CHECK(toml.find("name = \"demo\"") != std::string::npos);
    CHECK(toml.find("cxx_std = \"c++20\"") != std::string::npos);
    // core: the include is public (dependents inherited it), the rest private. Flags the
    // project added to CMAKE_CXX_FLAGS stay, CMake's defaults (in the cache) go.
    CHECK(toml.find("[target.core]\ntype = \"static\"\nsources = [\"core/*.cpp\"]\ndefines = [\"FROM_FLAGS=1\", \"CORE_BUILDING\", \"ADDED\"]\n"
                    "compile_options = [\"-fno-rtti\", \"-Wall\"]\npublic.includes = [\"core/include\"]\n") != std::string::npos);
    CHECK(toml.find("[[target.core.when]]\ncfg = 'config = \"debug\"'\ndefines = [\"CORE_DEBUG\"]") !=
          std::string::npos);
    // mid passes core on (app sees core's include through mid only).
    CHECK(toml.find("[target.mid]\ntype = \"shared\"\nsources = [\"mid/m.cpp\"]\npublic_deps = [\"core\"]\n"
                    "defines = [\"MID_BUILDING\"]\n") != std::string::npos);
    // app: only its direct dep; the unexplained include stays, with a note.
    CHECK(toml.find("deps = [\"mid\"]\nincludes = [\"iface\"]\nlink_libraries = [\"m\"]") != std::string::npos);
    CHECK(toml.find("INTERFACE or IMPORTED target") != std::string::npos);
    // The test: type, args relative to the project, labels, timeout, TODO for the rest.
    CHECK(toml.find("[target.unit]\n# TODO: test 'unit' sets ENVIRONMENT") != std::string::npos);
    CHECK(toml.find("type = \"test\"") != std::string::npos);
    CHECK(toml.find("test.args = [\"t/data\"]\ntest.labels = [\"fast\"]\ntest.timeout = 30\ntest.working_dir = \"t\"") != std::string::npos);
    // The custom target is a project-wide note; [configs] only says what differs from Windhover's defaults.
    CHECK(toml.find("# Note: add_custom_target() commands stay in CMake") != std::string::npos);
    CHECK(r.todos.size() == 1);  // only ENVIRONMENT needs a person
    CHECK(toml.find("[configs.debug]\n\n[configs.release]\ndebug_info = \"embedded\"\n") != std::string::npos);
    CHECK(toml.find("[target.docs]") == std::string::npos);
}

TEST_CASE("import cmake: private libraries of shared ones, file names and precompiled headers") {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / "import-shared";
    fs::remove_all(root);
    for (const char* f : {"core.cpp", "extra.cpp", "app.cpp", "pch.h"}) touch(root / f);
    fa::Codemodel cm;
    cm.sourceDir = root;
    cm.buildDir = root / "build";
    for (const std::string cfg : {"Debug", "Release"}) {
        fa::Configuration c;
        c.name = cfg;
        const std::string postfix = cfg == "Debug" ? "d" : "";
        auto core = target("core", "SHARED_LIBRARY", {"core.cpp"});
        core.artifacts = {cfg + "/libcore" + postfix + ".so"};
        // Links core privately, so app, which uses both, has to name both.
        auto extra = target("extra", "SHARED_LIBRARY", {"extra.cpp"});
        extra.dependencies = {"core::@1"};
        extra.artifacts = {cfg + "/libfancy.so"};
        extra.link = {{core.artifacts[0], "libraries", {}}};
        auto twin = target("twin", "SHARED_LIBRARY", {"extra.cpp"});
        twin.artifacts = {cfg + "/libfancy.so"};
        auto app = target("app", "EXECUTABLE", {"app.cpp"});
        app.dependencies = {"core::@1", "extra::@1"};
        app.link = {{extra.artifacts[0], "libraries", {}}, {core.artifacts[0], "libraries", {}}};
        app.hasPrecompileHeaders = true;
        app.cxxPrecompileHeaders = {(root / "pch.h").generic_string()};
        c.targets = {app, core, extra, twin};
        cm.configurations.push_back(std::move(c));
    }
    const auto r = exporter::importCmake(cm, {});
    INFO(r.toml);
    CHECK(r.toml.find("[target.app]\ntype = \"executable\"\npch = \"pch.h\"\nsources = [\"app.cpp\"]\ndeps = [\"extra\", \"core\"]") != std::string::npos);
    CHECK(r.toml.find("[target.core]\ntype = \"shared\"\nsources") != std::string::npos);  // not "cored"
    CHECK(r.toml.find("[target.extra]\ntype = \"shared\"\noutput_name = \"fancy\"") != std::string::npos);
    CHECK(r.toml.find("output_name = \"fancy\"") == r.toml.rfind("output_name = \"fancy\""));  // twin keeps its own name
    CHECK(r.todos.empty());
}

TEST_CASE("import cmake: extra configurations keep CMake's first one the default") {
    fa::Codemodel cm;
    cm.sourceDir = fs::path(WINDHOVER_TEST_TMP) / "import-configs";
    cm.buildDir = cm.sourceDir / "build";
    for (const char* n : {"Debug", "Release", "RelWithDebInfo", "MinSizeRel"}) cm.configurations.push_back({n, {}});
    const auto toml = exporter::importCmake(cm, {}).toml;
    INFO(toml);
    const auto debug = toml.find("[configs.debug]"), release = toml.find("[configs.release]"),
               rwdi = toml.find("[configs.relwithdebinfo]\ninherits = \"release\""),
               msr = toml.find("[configs.minsizerel]\ninherits = \"release\"\noptimize = \"size\"");
    REQUIRE(debug != std::string::npos);
    CHECK(debug < release);
    CHECK(release < rwdi);
    CHECK(rwdi < msr);
    CHECK(msr != std::string::npos);
}

TEST_CASE("import cmake: many programs get component builds in debug") {
    fa::Codemodel cm;
    cm.sourceDir = fs::path(WINDHOVER_TEST_TMP) / "import-many";
    cm.buildDir = cm.sourceDir / "build";
    cm.configurations.push_back({"Debug", {}});
    const std::string expected = "[configs.debug]\nlink_mode = \"auto\"";
    for (int i = 0; i < 7; ++i) {
        const std::string n = "t" + std::to_string(i);
        touch(cm.sourceDir / (n + ".cpp"));
        cm.configurations[0].targets.push_back(target(n, "EXECUTABLE", {n + ".cpp"}));
    }
    CHECK_FALSE(exporter::importCmake(cm, {}).toml.contains(expected));
    touch(cm.sourceDir / "t7.cpp");
    cm.configurations[0].targets.push_back(target("t7", "EXECUTABLE", {"t7.cpp"}));
    CHECK(exporter::importCmake(cm, {}).toml.contains(expected));
}

TEST_CASE("import cmake: optimized configurations keep their optimization level and lack of debug info") {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / "import-release";
    touch(root / "a.cpp");
    const auto import = [&](std::vector<std::pair<std::string, std::string>> configs, const std::string& releaseFlags = {}) {
        fa::Codemodel cm;
        cm.sourceDir = root;
        cm.buildDir = root / "build";
        for (const auto& [name, flags] : configs) {
            fa::Configuration c;
            c.name = name;
            c.targets = {target("a", "STATIC_LIBRARY", {"a.cpp"})};
            c.targets[0].compileGroups[0].fragments = {{flags, {}, false}};
            cm.configurations.push_back(std::move(c));
        }
        cm.cache["CMAKE_CXX_FLAGS_RELEASE"] = releaseFlags;
        return exporter::importCmake(cm, {}).toml;
    };
    // debug is declared first, so it stays the default.
    CHECK(import({{"Release", "-O3 -DNDEBUG"}}).find("[configs.debug]\n\n[configs.release]\noptimize = \"max\"\ndebug_info = \"none\"") != std::string::npos);
    CHECK(import({{"Release", "-O2 -g -DNDEBUG"}}).find("[configs.release]\ndebug_info = \"embedded\"\n") != std::string::npos);
    CHECK(import({{"Debug", "-g"}}).find("[configs.") == std::string::npos);
    // A tree without a Release configuration: its cache has the flags.
    CHECK(import({{"Debug", "/Zi /Od"}}, "/MD /O2 /Ob2 /DNDEBUG").find("[configs.debug]\n\n[configs.release]\ndebug_info = \"none\"") != std::string::npos);
    CHECK(import({{"RelWithDebInfo", "-O2 -g"}}, "-O3").find("debug_info = \"embedded\"\n\n[configs.release]\noptimize = \"max\"\ndebug_info = \"none\"") != std::string::npos);
    // What the others would inherit from release and should not is set back.
    const auto toml = import({{"Debug", "-g"}, {"Release", "-O3"}, {"RelWithDebInfo", "-O2 -g"}, {"MinSizeRel", "-Os"}});
    INFO(toml);
    CHECK(toml.find("[configs.relwithdebinfo]\ninherits = \"release\"\noptimize = \"speed\"\ndebug_info = \"embedded\"\n") != std::string::npos);
    CHECK(toml.find("[configs.minsizerel]\ninherits = \"release\"\noptimize = \"size\"\n\n") != std::string::npos);
}

TEST_CASE("import cmake: no standard flag, unread _EXPORTS defines, libraries at the top of the build folder") {
    fa::Codemodel cm;
    cm.sourceDir = fs::path(WINDHOVER_TEST_TMP) / "import-exports";
    cm.buildDir = cm.sourceDir / "build";
    fs::remove_all(cm.sourceDir);
    fs::create_directories(cm.sourceDir);
    std::ofstream(cm.sourceDir / "used.cpp") << "#ifdef used_EXPORTS\n#endif\n";
    std::ofstream(cm.sourceDir / "app.cpp") << "int main() {}\n";
    auto used = target("used", "SHARED_LIBRARY", {"used.cpp"});
    used.artifacts = {"libused.so"};
    used.compileGroups[0].standard = "11";  // a minimum (cxx_std_11): no flag
    used.compileGroups[0].defines = {{"used_EXPORTS", {}, false}};
    auto un = target("un-used", "SHARED_LIBRARY", {"used.cpp"});
    un.artifacts = {"libun-used.so"};
    un.compileGroups[0].standard.clear();
    un.compileGroups[0].defines = {{"un_used_EXPORTS", {}, false}};
    auto app = target("app", "EXECUTABLE", {"app.cpp"});
    app.compileGroups[0].standard.clear();
    app.link = {{"libused.so.1.2", "libraries", {}}};
    cm.configurations.push_back({"Debug", {used, un, app}});
    exporter::CmakeImportOptions opts;
    opts.compilerCxxStandard = "17";
    const auto toml = exporter::importCmake(cm, opts).toml;
    INFO(toml);
    CHECK(toml.find("cxx_std = \"c++17\"") != std::string::npos);
    CHECK(toml.find("\"used_EXPORTS\"") != std::string::npos);
    CHECK(toml.find("un_used_EXPORTS") == std::string::npos);
    CHECK(toml.find("libused.so.1.2") == std::string::npos);
}

TEST_CASE("import cmake: C with GNU extensions, old standards, dotted names, tests judged by output") {
    fa::Codemodel cm;
    cm.sourceDir = fs::path(WINDHOVER_TEST_TMP) / "import-c";
    cm.buildDir = cm.sourceDir / "build";
    auto cbc = target("suite.cbc", "EXECUTABLE", {"cbc.c"});
    cbc.compileGroups[0].language = "C";
    cbc.compileGroups[0].standard = "99";
    cbc.compileGroups[0].fragments = {{"-std=gnu99", {}, false}};
    cbc.artifacts = {"Debug/suite.cbc"};
    auto old = target("old", "EXECUTABLE", {"old.cpp"});
    old.compileGroups[0].standard = "98";
    old.artifacts = {"Debug/old.exe"};
    cm.configurations.push_back({"Debug", {cbc, old}});
    exporter::CmakeImportOptions opts;
    opts.tests.push_back({"old", "old_fails", {}, {}, 0, {"WILL_FAIL"}, {}});
    const auto toml = exporter::importCmake(cm, opts).toml;
    INFO(toml);
    CHECK(toml.find("cxx_std = \"c++11\"") != std::string::npos);  // 98 is older than 11
    CHECK(toml.find("[defaults]\nstd_pch = true") != std::string::npos);
    CHECK(toml.find("\nproject_pch = true") != std::string::npos);
    CHECK(toml.find("c_std =") == std::string::npos);
    CHECK(toml.find("c_std is left out") != std::string::npos);
    CHECK(toml.find("output_name = \"suite.cbc\"") != std::string::npos);
    CHECK(toml.find("output_name = \"old") == std::string::npos);
    CHECK(toml.find("type = \"test\"") == std::string::npos);  // Windhover judges by exit code only
    CHECK(toml.find("left out: old_fails") != std::string::npos);
    CHECK(toml.find("set test.working_dir") != std::string::npos);
}

TEST_CASE("import cmake: CMake's own target for the std module becomes import_std") {
    fa::Codemodel cm;
    cm.sourceDir = fs::path(WINDHOVER_TEST_TMP) / "import-std";
    cm.buildDir = cm.sourceDir / "build";
    fs::remove_all(cm.sourceDir);
    fs::create_directories(cm.sourceDir);
    std::ofstream(cm.sourceDir / "app.cpp") << "import std;\nint main() {}\n";
    std::ofstream(cm.sourceDir / "core.cppm") << "export module core;\n";
    auto synth = target("@cmake_cxx_std@synth_0", "INTERFACE_LIBRARY", {"/llvm/std.cppm"});
    auto core = target("core", "STATIC_LIBRARY", {"core.cppm"});
    core.dependencies = {synth.id};
    auto app = target("app", "EXECUTABLE", {"app.cpp"});
    app.dependencies = {synth.id, core.id};
    cm.configurations.push_back({"Debug", {synth, core, app}});
    const auto toml = exporter::importCmake(cm, {}).toml;
    INFO(toml);
    CHECK(toml.find("cxx_std_") == std::string::npos);
    CHECK(toml.find("[target.app]\ntype = \"executable\"\nimport_std = true\n") != std::string::npos);
    CHECK(toml.find("[target.core]\ntype = \"static\"\nsources") != std::string::npos);
}

TEST_CASE("import cmake: OBJECT libraries stay dependencies of every target that takes their objects") {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / "import-objects";
    fs::remove_all(root);
    for (const char* f : {"one.cpp", "two.cpp", "main.cpp"}) touch(root / f);

    fa::Codemodel cm;
    cm.sourceDir = root;
    cm.buildDir = root / "build";
    cm.projectName = "objects";
    fa::Configuration c;
    auto one = target("one", "OBJECT_LIBRARY", {"one.cpp"});
    one.artifacts = {"CMakeFiles/one.dir/./one.cpp.o"};
    auto two = target("two", "OBJECT_LIBRARY", {"two.cpp"});
    two.artifacts = {"CMakeFiles/two.dir/./two.cpp.o"};
    two.dependencies = {one.id};
    auto lib = target("lib", "SHARED_LIBRARY", {});
    lib.artifacts = {"liblib.so"};
    lib.dependencies = {one.id, two.id};
    lib.sources = {{"build/CMakeFiles/one.dir/one.cpp.o", false, -1}, {"build/CMakeFiles/two.dir/two.cpp.o", false, -1}};
    auto app = target("app", "EXECUTABLE", {"main.cpp"});
    app.artifacts = {"app"};
    app.dependencies = {lib.id, one.id, two.id};  // through lib alone
    c.targets = {one, two, lib, app};
    cm.configurations.push_back(c);

    const std::string toml = exporter::importCmake(cm, {}).toml;
    INFO(toml);
    CHECK(toml.contains("[target.one]\ntype = \"object\"\nsources = [\"one.cpp\"]\n"));
    CHECK(toml.contains("[target.lib]\ntype = \"shared\"\ndeps = [\"one\", \"two\"]\n"));
    CHECK(toml.contains("[target.app]\ntype = \"executable\"\nsources = [\"main.cpp\"]\ndeps = [\"lib\"]\n"));
}

TEST_CASE("import cmake: a tree built with MSVC keeps the compiler's own rules") {
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / "import-msvc";
    fs::remove_all(root);
    touch(root / "a.cpp");
    fa::Codemodel cm;
    cm.sourceDir = root;
    cm.buildDir = root / "build";
    fa::Configuration c;
    c.name = "Debug";
    c.targets.push_back(target("a", "STATIC_LIBRARY", {"a.cpp"}));
    cm.configurations.push_back(c);
    exporter::CmakeImportOptions opts;
    CHECK_FALSE(exporter::importCmake(cm, opts).toml.contains("conformance"));
    opts.msvc = true;
    CHECK(exporter::importCmake(cm, opts).toml.contains("conformance = \"clang-cl\""));
    cm.configurations[0].targets[0].compileGroups[0].fragments.push_back(own("/permissive-", "target_compile_options"));
    CHECK_FALSE(exporter::importCmake(cm, opts).toml.contains("conformance"));
}
