// Which module a source declares and imports (model/modules.hpp).
#include "catch_amalgamated.hpp"

#include <cmakeplus/model/modules.hpp>

using namespace cmakeplus::model;
using Kind = ModuleUnit::Kind;
using Names = std::vector<std::string>;

TEST_CASE("modules: what a unit declares") {
    CHECK(scanModuleUnit("int x;").kind == Kind::None);

    auto u = scanModuleUnit("module;\n#include <vector>\nexport module app.core;\nimport app.log;\nexport import app.types;\n");
    CHECK(u.kind == Kind::Interface);
    CHECK(u.name == "app.core");
    CHECK(u.imports == Names{"app.log", "app.types"});
    CHECK(u.importable());

    u = scanModuleUnit("export module app:part;\nimport :other;\n");
    CHECK(u.kind == Kind::Interface);
    CHECK(u.name == "app:part");
    CHECK(u.imports == Names{"app:other"});

    u = scanModuleUnit("module app:detail;\n");
    CHECK(u.kind == Kind::InternalPartition);
    CHECK(u.importable());

    u = scanModuleUnit("module app;\nimport std;\n");
    CHECK(u.kind == Kind::Implementation);
    CHECK(u.imports == Names{"app", "std"});  // it reads its own interface
    CHECK_FALSE(u.importable());

    CHECK(scanModuleUnit("export module a [[deprecated]];").name == "a");
    CHECK(scanModuleUnit("export module a;\nmodule :private;\n").imports.empty());
}

TEST_CASE("modules: comments, literals, splices and odd spacing") {
    CHECK(scanModuleUnit("// import a;\n/* import b;\nimport c; */\n").imports.empty());
    CHECK(scanModuleUnit("auto s = R\"x(\nimport a;\n)\" \nimport b;\n)x\";\n").imports.empty());
    CHECK(scanModuleUnit("const char* s = \"\\\"\";\nimport a;\n").imports == Names{"a"});
    CHECK(scanModuleUnit("int n = 1'000'000;\nimport a;\n").imports == Names{"a"});
    CHECK(scanModuleUnit("/* one */ import /* two */ a . b /* three */ ; // four\r\n").imports == Names{"a.b"});
    CHECK(scanModuleUnit("import \\\n  a;\n").imports == Names{"a"});
    CHECK(scanModuleUnit("import a; import b;").imports == Names{"a", "b"});
    // Every branch counts: an edge too many costs less than one too few.
    CHECK(scanModuleUnit("#if X\nimport a;\n#else\nimport b;\n#endif\n").imports == Names{"a", "b"});
}

TEST_CASE("modules: header units and ordinary names are not modules") {
    CHECK(scanModuleUnit("import <vector>;\nimport \"x.h\";\n").imports.empty());
    CHECK(scanModuleUnit("int import = 1;\nimport = 2;\nmodule->load();\nimport(x);\n").kind == Kind::None);
    CHECK(scanModuleUnit("int import = 1;\nimport = 2;\nimport(x);\n").imports.empty());
}

TEST_CASE("modules: only what changes the graph changes the text") {
    const auto text = [](std::string_view s) { return scanModuleUnit(s).text(); };
    CHECK(text("export module a;\nimport b;\nint f();") == text("// new\nexport module a;\nimport b;\nint g();"));
    CHECK(text("export module a;\nimport b;") != text("export module a;\nimport c;"));
    CHECK(text("export module a;") != text("module a;"));
}

TEST_CASE("modules: file names") {
    CHECK(isModuleFile("src/a.cppm"));
    CHECK(isModuleFile("src/A.IXX"));
    CHECK_FALSE(isModuleFile("src/a.cpp"));
    CHECK_FALSE(isModuleFile("cppm"));
}
