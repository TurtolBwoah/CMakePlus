// The template engine of [[target.X.configure]]; its checks run a real compiler
// in tests/integration/features_test.py.
#include "catch_amalgamated.hpp"

#include <cmakeplus/exec/configure.hpp>

using namespace cmakeplus;

TEST_CASE("configure: #cmakedefine and @NAME@ follow CMake's configure_file") {
    const exec::ConfigureValues v{{"ON_", "1"}, {"OFF_", "OFF"}, {"ZERO", "0"}, {"NF", "X-NOTFOUND"}, {"LIB", "\"libx.so\""}, {"N", "7"}};
    CHECK(exec::renderConfigureTemplate("#cmakedefine ON_ 1\n", v) == "#define ON_ 1\n");
    CHECK(exec::renderConfigureTemplate("#cmakedefine ON_\n", v) == "#define ON_\n");
    CHECK(exec::renderConfigureTemplate("#cmakedefine LIB @LIB@\n", v) == "#define LIB \"libx.so\"\n");
    CHECK(exec::renderConfigureTemplate("#cmakedefine OFF_ 1\n#cmakedefine ZERO\n#cmakedefine NF\n#cmakedefine MISSING @MISSING@\n", v) ==
          "/* #undef OFF_ */\n/* #undef ZERO */\n/* #undef NF */\n/* #undef MISSING */\n");
    CHECK(exec::renderConfigureTemplate("#  cmakedefine01 ON_\n#cmakedefine01 ZERO\n", v) == "#  define ON_ 1\n#define ZERO 0\n");
    CHECK(exec::renderConfigureTemplate("int n = @N@ + ${N}; // a@b.c @ ${ @MISSING@.", v) == "int n = 7 + 7; // a@b.c @ ${ .");
    CHECK(exec::renderConfigureTemplate("#cmakedefine ON_ 1\r\nx\r\n", v) == "#define ON_ 1\r\nx\r\n");
}

TEST_CASE("configure: macro names of checks") {
    CHECK(exec::checkMacro("sys/types.h") == "HAVE_SYS_TYPES_H");
    CHECK(exec::checkMacro("_Exit") == "HAVE__EXIT");
}
