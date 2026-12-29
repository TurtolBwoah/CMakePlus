#include "catch_amalgamated.hpp"

#include <windhover/fp/decls.hpp>

using namespace windhover;
using fp::Words;

namespace {

fp::HeaderEdit edit(const std::string& before, const std::string& after, std::string_view macros = {}) {
    const std::string x = "#pragma once\n" + before, y = "#pragma once\n" + after;  // the headers refer to them
    const auto a = fp::parseHeader(x), b = fp::parseHeader(y);
    REQUIRE(a);
    REQUIRE(b);
    fp::Macros m;
    m.read(macros);
    m.close();
    return fp::compareHeaders(*a, *b, m);
}

// What is tainted in `text` once `names` are.
Words spreadIn(const std::string& text, Words names, bool& root) {
    const std::string whole = "#pragma once\n" + text;
    const auto h = fp::parseHeader(whole);
    REQUIRE(h);
    root = false;
    fp::spread(*h, names, root);
    return names;
}

}  // namespace

TEST_CASE("a new declaration only matters to who says its name") {
    const auto e = edit("struct A { int x; };\n", "struct A { int x; };\ninline int f() { return 1; }\n");
    CHECK(e.everything.empty());
    CHECK(e.names == Words{"f"});
    CHECK(e.tokensChanged);
}

TEST_CASE("a changed class taints its name, a changed member body only the function") {
    CHECK(edit("struct A { int x; };", "struct A { long x; };").names.contains("A"));
    const auto e = edit("struct A { int f() { return 1; } int x; };", "struct A { int f() { return 2; } int x; };");
    CHECK(e.everything.empty());
    CHECK(e.names.empty());
    REQUIRE(e.bodies.size() == 1);
    CHECK(e.bodies[0].name == "f");
    CHECK_FALSE(e.bodies[0].constant);
}

TEST_CASE("bodies that matter without a call are marked") {
    const auto c = edit("constexpr int f() { return 1; }", "constexpr int f() { return 2; }");
    REQUIRE(c.bodies.size() == 1);
    CHECK(c.bodies[0].constant);
    const auto d = edit("inline auto f() { return 1; }", "inline auto f() { return 2l; }");
    REQUIRE(d.bodies.size() == 1);
    CHECK(d.bodies[0].constant);
    const auto h = edit("__attribute__((always_inline)) inline int f() { return 1; }", "__attribute__((always_inline)) inline int f() { return 2; }");
    REQUIRE(h.bodies.size() == 1);
    CHECK(h.bodies[0].hidden);
    // In every object, whether anything calls it or not.
    const auto s = edit("static int f() { return 1; }", "static int f() { return 2; }");
    REQUIRE(s.bodies.size() == 1);
    CHECK(s.bodies[0].emitted);
}

TEST_CASE("what may matter to everybody does") {
    CHECK_FALSE(edit("int x = 1;", "int x = 2;").everything.empty());
    CHECK_FALSE(edit("#pragma pack(1)\n", "#pragma pack(2)\n").everything.empty());
    CHECK_FALSE(edit("namespace a { }\nusing namespace a;\n", "namespace a { }\n").everything.empty());
    CHECK_FALSE(edit("static Registrar r;", "static Registrar r(1);").everything.empty());
    const auto a = fp::parseHeader("inline int f() { return 1; }");
    REQUIRE(a);
    CHECK_FALSE(fp::compareHeaders(*a, *a, {}).everything.empty());  // no include guard
    CHECK_FALSE(fp::parseHeader("#pragma once\nstruct A {"));
}

TEST_CASE("macros: a changed one taints its name, a moved __LINE__ the function around it") {
    CHECK(edit("#define M 1\n", "#define M 2\n").names == Words{"M"});
    const std::string body = "inline void f() { CHECK(1); }\n";
    const auto e = edit(body, "\n" + body, "#define CHECK(x) log(__LINE__, x)\n");
    CHECK(e.everything.empty());
    CHECK_FALSE(e.tokensChanged);
    REQUIRE(e.bodies.size() == 1);
    CHECK(e.bodies[0].name == "f");
    CHECK(edit(body, "\n" + body, "#define CHECK(x) x\n").bodies.empty());

    fp::Macros m;
    m.read("#define MAKE(n) int get_##n();\n#define PLAIN(n) n\n");
    m.close();
    fp::Macros::Uses uses;
    m.readUses("MAKE(size)\n", uses);
    m.addUses(uses);
    Words makers;
    m.makersOf("get_size", makers);
    CHECK(makers == Words{"MAKE"});
    makers.clear();
    m.makersOf("get_other", makers);
    CHECK(makers.empty());
}

TEST_CASE("lines: where each one went, 0 when that has no answer") {
    const auto e = edit("int a();\nint b();\nint c();\n", "int a();\n\n\nint b(); int c();\n");
    REQUIRE(e.lines.size() > 4);
    CHECK(e.lines[2] == 2);
    CHECK(e.lines[3] == 5);
    CHECK(e.lines[4] == 0);  // in another column
}

TEST_CASE("taint spreads through what mentions a name") {
    bool root = false;
    const auto n = spreadIn("struct B { A a; };\nstruct C { B b; };\nstruct D { int x; };\n", {"A"}, root);
    CHECK(n == Words{"A", "B", "C"});
    CHECK_FALSE(root);
    (void)spreadIn("static A a;\n", {"A"}, root);
    CHECK(root);
}

TEST_CASE("module interfaces: functions belong to one object, imports to the frame") {
    const std::string text = "module;\n#include <map>\nexport module m;\nimport other;\nexport struct S { int a; };\n"
                             "export int f(int x) { return x; }\nexport {\ninline int g() { return 1; }\n}\nexport namespace n { int v; }\n";
    const auto edit = [&](std::string_view from, std::string_view to) {
        std::string changed = text;
        changed.replace(changed.find(from), from.size(), to);
        const auto a = fp::parseHeader(text), b = fp::parseHeader(changed);
        REQUIRE(a);
        REQUIRE(b);
        fp::Macros none;
        none.close();
        return fp::compareHeaders(*a, *b, none);
    };
    auto e = edit("return x;", "return x + 1;");
    CHECK(e.everything.empty());
    REQUIRE(e.bodies.size() == 1);
    CHECK_FALSE(e.bodies[0].emitted);
    e = edit("export int f", "export int added() { return 2; }\nexport int f");
    CHECK(e.everything.empty());
    CHECK(e.names == fp::Words{"added"});
    e = edit("int a;", "int a, b;");
    CHECK(e.everything.empty());
    CHECK(e.names.contains("S"));
    CHECK_FALSE(edit("import other;", "import another;").everything.empty());
}
