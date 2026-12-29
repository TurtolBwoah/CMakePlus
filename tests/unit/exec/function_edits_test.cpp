#include "catch_amalgamated.hpp"

#include <windhover/exec/function_edits.hpp>

using namespace windhover;

namespace {

const std::string kBefore = "int a;\n"
                            "int f(int x) {\n"
                            "    return x + g;\n"
                            "}\n"
                            "template <class T> T t(T x) { return __LINE__; }\n"
                            "int h() { return __LINE__; }\n";

// As the compiler writes it down.
exec::SourceFunctions functionsOf(const std::string& s) {
    const auto line = [&](std::string_view name, bool editable) {
        const auto at = s.find(name), body = s.find('{', at);
        return "F " + std::to_string(at) + ' ' + std::to_string(body) + ' ' + std::to_string(s.find('}', body) + 1) + (editable ? " 1\n" : " 0\n");
    };
    const auto first = s.find("__LINE__"), second = s.find("__LINE__", first + 1);
    const auto known = exec::readSourceFunctions(line("f(", true) + line("t(", false) + line("h(", true) + "U g\nP " + std::to_string(first) + "\nP " +
                                                 std::to_string(second) + "\nQ _Z1fi 1\nend\n");
    REQUIRE(known);
    return *known;
}

std::optional<exec::FunctionEdit> edit(std::string_view from, std::string_view to) {
    std::string after = kBefore;
    after.replace(after.find(from), from.size(), to);
    return exec::findFunctionEdit(kBefore, after, functionsOf(kBefore));
}

}  // namespace

TEST_CASE("function edits: a record that was cut off counts for nothing") {
    CHECK_FALSE(exec::readSourceFunctions("F 1 2 3 1\n"));
    CHECK_FALSE(exec::readSourceFunctions("F 1 x 3 1\nend\n"));
    CHECK_FALSE(exec::readSourceFunctions(""));
    CHECK(exec::readSourceFunctions("Q _Z1fv 1\nend\n")->quiet.at("_Z1fv"));
}

TEST_CASE("function edits: only bodies may change") {
    const auto e = edit("x + g", "x * 2 + g");
    REQUIRE(e);
    REQUIRE(e->functions.size() == 1);
    CHECK(kBefore.substr(e->functions[0].first, 5) == "f(int");
    CHECK(e->lines == std::vector<std::uint32_t>{0, 1, 2, 2, 2, 5, 6});
    CHECK(edit("int a;", "int a; // comment")->functions.empty());

    CHECK_FALSE(edit("int a;", "int b;"));
    CHECK_FALSE(edit("int f(int x) {", "int f(int x) noexcept {"));
    CHECK_FALSE(edit("return __LINE__; }\nint", "return 1; }\nint"));  // the template
    CHECK_FALSE(edit("x + g", "x"));                                    // the last use of `g`: clang may warn
    CHECK_FALSE(edit("x + g", "x + g; }"));
    CHECK_FALSE(edit("return x + g;", "\n#if A\n    return x + g;\n#endif\n"));
}

TEST_CASE("function edits: moved lines") {
    // The template says its line, and nobody knows for whom it was instantiated.
    CHECK_FALSE(edit("x + g;", "x +\n g;"));
    // The last function says its line too, and is made again.
    const auto e = edit("int h", "\nint h");
    REQUIRE(e);
    REQUIRE(e->functions.size() == 1);
    CHECK(e->lines == std::vector<std::uint32_t>{0, 1, 2, 3, 4, 5, 7});
}

TEST_CASE("function edits: warnings move with their lines") {
    exec::FunctionEdit e;
    e.lines = {0, 1, 2, 3, 6, 7, 1000};
    e.old = {{3, 3}};
    const auto move = [&](std::string_view s) { return exec::moveMessages(s, "src/a.cpp", e); };
    CHECK(move("src/a.cpp:4:7: warning: x\n    4 | code\n      | ^\nb.h:5:1: note: y\n    5 | other\n1 warning generated.\n") ==
          "src/a.cpp:6:7: warning: x\n    6 | code\n      | ^\nb.h:5:1: note: y\n    5 | other\n1 warning generated.\n");
    CHECK(move("\x1b[1msrc/a.cpp:6:7: \x1b[0mwarning\n    6 | code\n") == "\x1b[1msrc/a.cpp:1000:7: \x1b[0mwarning\n 1000 | code\n");
    CHECK(move("In file included from src/a.cpp:4:\n") == "In file included from src/a.cpp:6:\n");
    CHECK_FALSE(move("src/a.cpp:3:7: warning: in the changed function\n"));
    CHECK(move("") == "");
}

TEST_CASE("function edits: something that is no object") {
    CHECK_FALSE(exec::patchObject("", "", "C _Z1fv\nend\n", {}));
    CHECK_FALSE(exec::patchObject("\x7f" "ELF", "\x7f" "ELF", "C _Z1fv\nend\n", {}));
}
