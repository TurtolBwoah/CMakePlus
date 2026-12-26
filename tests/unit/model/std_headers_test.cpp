#include <cmakeplus/model/project_pch.hpp>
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
    const ScanTarget linux{};
    ScanTarget windows;
    windows.windows = windows.msvc = true;
    CHECK(definesLibraryMacro("#define _GLIBCXX_DEBUG\n", linux));
    CHECK(definesLibraryMacro("#  define _USE_MATH_DEFINES 1\n", linux));
    CHECK(definesLibraryMacro("#undef _FORTIFY_SOURCE\n", linux));
    CHECK(definesLibraryMacro("#define private public\n#include <sstream>\n", linux));
    CHECK_FALSE(definesLibraryMacro("#ifndef __MY_HEADER_H__\n#define __MY_HEADER_H__\n#define NOMINMAX\n#endif\n", linux));
    CHECK_FALSE(definesLibraryMacro("// #define _GLIBCXX_DEBUG\n#define privateer 1\n", linux));
    // Of Microsoft's library: read by no other.
    CHECK(definesLibraryMacro("#define _CRTDBG_MAP_ALLOC\n", windows));
    CHECK_FALSE(definesLibraryMacro("#define _CRTDBG_MAP_ALLOC\n", linux));
    // Of the other two: not read by Microsoft's.
    CHECK_FALSE(definesLibraryMacro("#define _GLIBCXX_DEBUG\n#define _LIBCPP_NO_EXCEPTIONS\n", windows));
    CHECK(definesLibraryMacro("#define _USE_MATH_DEFINES\n", windows));
    // Only changes what libc++'s headers include (fmt).
    CHECK_FALSE(definesLibraryMacro("#define _LIBCPP_REMOVE_TRANSITIVE_INCLUDES\n", linux));
    // Lines that are not read here.
    CHECK_FALSE(definesLibraryMacro("#ifdef _WIN32\n#define _USE_MATH_DEFINES\n#endif\n", linux));
    const std::string_view leaks = "#if defined(LEAKS) && defined(_DEBUG)\n#define _CRTDBG_MAP_ALLOC\n#endif\n";
    CHECK(definesLibraryMacro(leaks, windows));
    windows.debugRuntime = false;
    CHECK_FALSE(definesLibraryMacro(leaks, windows));
    windows.debugRuntime = true;
    std::set<std::uint64_t> macros;
    windows.macros = &macros;
    CHECK_FALSE(definesLibraryMacro(leaks, windows));
    macros.insert(macroId("LEAKS"));
    CHECK(definesLibraryMacro(leaks, windows));
    CHECK(definesLibraryMacro("#ifdef _SOME_LIBRARY\n#define _CRTDBG_MAP_ALLOC\n#endif\n", windows));
}

TEST_CASE("quietMacros: macros that only turn off warnings", "[std_pch]") {
    const std::string_view text = "#define _CRT_SECURE_NO_WARNINGS\n#ifdef X\n#  define _SILENCE_ALL_CXX17_DEPRECATION_WARNINGS 1\n#endif\n#define _CRT_RAND_S\n";
    CHECK(quietMacros(text) == std::vector<std::string>{"_CRT_SECURE_NO_WARNINGS", "_SILENCE_ALL_CXX17_DEPRECATION_WARNINGS"});
    ScanTarget windows;
    windows.windows = windows.msvc = true;
    CHECK_FALSE(definesLibraryMacro("#define _CRT_SECURE_NO_WARNINGS\n", windows));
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
