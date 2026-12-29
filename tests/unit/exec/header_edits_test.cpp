#include "catch_amalgamated.hpp"

#include <windhover/exec/header_edits.hpp>
#include <windhover/exec/object_lines.hpp>
#include <windhover/platform/fs.hpp>

#include <filesystem>

using namespace windhover;
namespace fs = std::filesystem;

namespace {

std::string write(std::string_view name, std::string_view text) {
    const fs::path file = fs::path(WINDHOVER_TEST_TMP) / "header_edits" / name;
    fs::create_directories(file.parent_path());
    REQUIRE(platform::atomicWrite(file, text));
    return platform::toUtf8(file);
}

}  // namespace

TEST_CASE("only the readers that use what changed in a header are affected") {
    const std::string before = "#pragma once\nstruct A { int a; };\nstruct B { A a; };\nstruct C { int c; };\n";
    const std::string after = "#pragma once\nstruct A { int a, extra; };\nstruct B { A a; };\nstruct C { int c; };\n";
    exec::HeaderReaders r;
    r.files = {{write("h.h", after), true},
               {write("direct.cpp", "#include \"h.h\"\nA a;\n"), true},
               {write("through.cpp", "#include \"h.h\"\nB b;\n"), true},
               {write("other.cpp", "#include \"h.h\"\nC c;\n"), true},
               {write("wrap.h", "#pragma once\n#include \"h.h\"\nusing Wrapped = B;\n"), true},
               {write("wrapped.cpp", "#include \"wrap.h\"\nWrapped w;\n"), true}};
    r.readers = {{{1, 0}, "", ""}, {{2, 0}, "", ""}, {{3, 0}, "", ""}, {{5, 4, 0}, "", ""}};
    const auto plan = exec::planHeaderEdits({{0, before, after}}, r);
    CHECK(plan.affected == std::vector<char>{1, 1, 0, 1});

    // This matters to everybody.
    const auto all = exec::planHeaderEdits({{0, before, "#pragma once\nusing namespace std;\n" + after.substr(13)}}, r);
    CHECK(all.affected == std::vector<char>{1, 1, 1, 1});
}

TEST_CASE("an object that is not understood is compiled again") {
    const std::vector<std::uint32_t> lines{0, 1, 3};
    const std::vector<exec::LineMove> moves{{"/p/h.h", &lines}};
    fp::Body f;
    f.name = "f";
    const std::string magic = "\x7f" "ELF";
    for (const std::string& bytes : std::vector<std::string>{"", magic, magic + "\2\1\1" + std::string(200, '\xff')}) {
        const std::string object = write("bad.o", bytes);
        CHECK_FALSE(exec::moveLines(object, "", "/p", moves).has_value());
        CHECK(exec::definesAny(object, {f}));
    }
    CHECK_FALSE(exec::moveLines("/no/such/file.o", "", "/p", moves).has_value());
}
