#include <cmakeplus/model/std_headers.hpp>

#include "catch_amalgamated.hpp"

using namespace cmakeplus::model;

TEST_CASE("standard headers are recognised", "[std_pch]") {
    CHECK(isStandardHeader("vector"));
    CHECK(isStandardHeader("cstdio"));
    CHECK(isStandardHeader("print"));
    CHECK_FALSE(isStandardHeader("stdio.h"));
    CHECK_FALSE(isStandardHeader("windows.h"));
    CHECK_FALSE(isStandardHeader("boost/optional.hpp"));
    CHECK_FALSE(isStandardHeader(""));
}

TEST_CASE("standardIncludes lists each standard angle include once, in order", "[std_pch]") {
    const auto hs = standardIncludes(
        "#include \"vector\"\n"
        "  #  include   <vector>  // comment\n"
        "#include <fmt/core.h>\n"
        "/* #include <map>\n"
        "   still a comment */ #include <set>\n"
        "#if 0\n"
        "#include <string>\n"
        "#endif\n"
        "#include <vector>\n"
        "int x; /* a comment that opens\n"
        "#include <deque>\n"
        "*/\n"
        "#include <cstdio>\r\n");
    // A comment counts as one space, so <set> after one is still a directive.
    CHECK(hs == std::vector<std::string>{"vector", "set", "string", "cstdio"});
}

TEST_CASE("projectIncludes lists the other includes", "[std_pch]") {
    const auto in = projectIncludes("#include \"a/b.h\"\n#include <vector>\n#include <fmt/core.h> // x\n#include MACRO\n");
    REQUIRE(in.size() == 2);
    CHECK(in[0].name == "a/b.h");
    CHECK(in[0].quoted);
    CHECK(in[1].name == "fmt/core.h");
    CHECK_FALSE(in[1].quoted);
}

TEST_CASE("definesLibraryMacro finds macros the standard headers read", "[std_pch]") {
    CHECK(definesLibraryMacro("#define _GLIBCXX_DEBUG\n", false));
    CHECK(definesLibraryMacro("#  define _USE_MATH_DEFINES 1\n", false));
    CHECK(definesLibraryMacro("#undef _FORTIFY_SOURCE\n", false));
    CHECK(definesLibraryMacro("#define private public\n#include <sstream>\n", false));
    CHECK_FALSE(definesLibraryMacro("#ifndef __MY_HEADER_H__\n#define __MY_HEADER_H__\n#define NOMINMAX\n#endif\n", false));
    CHECK_FALSE(definesLibraryMacro("// #define _GLIBCXX_DEBUG\n#define privateer 1\n", false));
    // Of Microsoft's library: read by no other.
    CHECK(definesLibraryMacro("#define _CRT_SECURE_NO_WARNINGS\n", true));
    CHECK_FALSE(definesLibraryMacro("#define _CRT_SECURE_NO_WARNINGS\n", false));
}

TEST_CASE("stdPchHazards finds defines before the last standard include", "[std_pch]") {
    const auto hz = stdPchHazards(
        "#include \"pch_free.h\"\n"
        "#define _USE_MATH_DEFINES\n"
        "#include <cmath>\n"
        "#undef min\n"
        "#pragma pack(push, 1)\n"
        "#include <vector>\n"
        "#define AFTER 1\n");
    REQUIRE(hz.size() == 3);
    CHECK(hz[0].line == 2);
    CHECK(hz[0].text == "#define _USE_MATH_DEFINES");
    CHECK(hz[0].header == "cmath");
    CHECK(hz[1].text == "#undef min");
    CHECK(hz[1].header == "vector");
    CHECK(hz[2].text == "#pragma pack(push, 1)");
    CHECK(stdPchHazards("#define X 1\nint main() {}\n").empty());
    CHECK(stdPchHazards("#include <vector>\n#define X 1\n").empty());
}
