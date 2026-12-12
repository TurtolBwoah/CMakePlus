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
