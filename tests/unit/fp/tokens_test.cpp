#include <cmakeplus/fp/tokens.hpp>

#include "catch_amalgamated.hpp"

#include <string>

using cmakeplus::fp::tokenPositionHash;

namespace {

bool same(const std::string& a, const std::string& b) {
    auto x = tokenPositionHash(a), y = tokenPositionHash(b);
    REQUIRE(x);
    REQUIRE(y);
    return x->hash == y->hash;
}

}  // namespace

TEST_CASE("token-position hash: comment and whitespace edits that move no token") {
    const std::string base = "#include <vector>\nint f() { return 1; } // one\n/* block */ int g();\n";
    CHECK(same(base, "#include <vector>\nint f() { return 1; } // two words\n/* block */ int g();\n"));
    CHECK(same(base, "#include <vector>\nint f() { return 1; } // one\n/* abcde */ int g();\n"));
    CHECK(same(base, "#include <vector>\nint f() { return 1; }\n/* block */ int g();\n"));
    CHECK(same(base, base + "// appended comment\n"));
    CHECK(same(base, "#include <vector>   \nint f() { return 1; } // one\n/* block */ int g();\n"));
    CHECK(same("a/**/b", "a    b"));
    CHECK(same("x = 1;\r\n// c\r\n", "x = 1;\r\n// d\r\n"));
}

TEST_CASE("token-position hash: edits that move or change tokens") {
    const std::string base = "int f() { return 1; }\n";
    CHECK_FALSE(same(base, "\nint f() { return 1; }\n"));        // __LINE__ moves
    CHECK_FALSE(same(base, " int f() { return 1; }\n"));         // columns move
    CHECK_FALSE(same(base, "int f() { return 2; }\n"));
    CHECK_FALSE(same("a++b", "a+ +b"));
    CHECK_FALSE(same("ab", "a b"));
    // A newline inside a comment does not end a directive; a real one does.
    CHECK_FALSE(same("#define X 1 /*\n*/ 2\n", "#define X 1 /**/\n   2\n"));
    // A splice continues a // comment onto the next line.
    CHECK_FALSE(same("// c\nint x;\n", "// c\\\nint x;\n"));
    CHECK_FALSE(same("// c \nint x;\n", "// c\\ \nint x;\n"));
}

TEST_CASE("token-position hash: comment markers inside literals and header names are text") {
    CHECK_FALSE(same("const char* s = \"// a\";\n", "const char* s = \"// b\";\n"));
    CHECK_FALSE(same("char c = '/'; /* x */\n", "char c = '*'; /* x */\n"));
    CHECK_FALSE(same("#include <a//b.h>\n", "#include <a//c.h>\n"));
    CHECK_FALSE(same("#if __has_include(<a/*b.h>)\n#endif\n", "#if __has_include(<a/*c.h>)\n#endif\n"));
    CHECK_FALSE(same("auto s = R\"x(// a\n)x\";\n", "auto s = R\"x(// b\n)x\";\n"));
    CHECK_FALSE(same("auto s = u8\"/* a */\";\n", "auto s = u8\"/* b */\";\n"));
    // Digit separators are not character literals.
    CHECK(same("int n = 1'000; // a\n", "int n = 1'000; // b\n"));
    // An unterminated literal (prose in #if 0) hashes the rest of its line.
    CHECK_FALSE(same("#if 0\ndon't // a\n#endif\n", "#if 0\ndon't // b\n#endif\n"));
}

TEST_CASE("token-position hash: gives up or flags what it cannot prove") {
    CHECK_FALSE(tokenPositionHash("int x; /* open"));
    CHECK_FALSE(tokenPositionHash("auto s = R\"(never closed"));
    CHECK_FALSE(tokenPositionHash("a ?" "?/\nb"));
    CHECK(tokenPositionHash("const char* t = __TIMESTAMP__;")->usesTimestamp);
    CHECK_FALSE(tokenPositionHash("const char* t = __DATE__;")->usesTimestamp);
}
