#include "catch_amalgamated.hpp"

#include <cmakeplus/exec/component.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <filesystem>

using namespace cmakeplus;
namespace fs = std::filesystem;
using Names = std::set<std::string>;

namespace {
const fs::path kFixtures = fs::path(CMAKEPLUS_SOURCE_DIR) / "tests" / "unit" / "exec" / "coff";

std::string slurp(const fs::path& p) {
    auto r = platform::readFile(p);
    REQUIRE(r);
    return *r;
}
}  // namespace

TEST_CASE("COFF objects: which symbols a component DLL exports") {
    // Both files are built from symbols.cpp.
    for (const char* file : {"symbols.obj", "symbols-bigobj.obj"}) {
        INFO(file);
        auto s = exec::readCoffSymbols(slurp(kFixtures / file));
        REQUIRE(s);
        CHECK(s->functions == Names{"??1Shape@@UEAA@XZ", "?area@Shape@@UEAAHXZ", "?marked@@YAHXZ", "?plain@@YAHH@Z", "DATA"});
        CHECK(s->templates == Names{"??$twice@H@@YAHH@Z"});
        CHECK(s->data == Names{"?constant@@3HB", "?count@Shape@@2HA", "?variable@@3HA"});
        CHECK(s->exported == Names{"?marked@@YAHXZ"});
        CHECK(s->undefined.contains("?elsewhere@@YAHXZ"));
    }
}

TEST_CASE("COFF objects: damaged files are errors") {
    for (const char* file : {"symbols.obj", "symbols-bigobj.obj"}) {
        const std::string full = slurp(kFixtures / file);
        for (std::size_t n = 0; n < full.size(); n += 3) (void)exec::readCoffSymbols(std::string_view(full).substr(0, n));
        for (std::size_t i = 0; i < full.size(); ++i) {
            std::string bad = full;
            bad[i] = static_cast<char>(0xFF);
            (void)exec::readCoffSymbols(bad);
        }
    }
    CHECK(exec::readCoffSymbols("").error().code == "E4102");
    CHECK(exec::readCoffSymbols("BC\xC0\xDE" + std::string(100, 'x')).error().code == "E4102");
    CHECK(exec::readCoffSymbols(std::string("\0\0\xFF\xFF\1\0", 6) + std::string(100, '\0')).error().code == "E4102");  // cl /GL
}

TEST_CASE("__export-symbols writes the .def file only when it changes") {
    const fs::path tmp = fs::path(CMAKEPLUS_TEST_TMP) / "component";
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    const std::string list = platform::toUtf8(tmp / "objects"), def = platform::toUtf8(tmp / "x.def");
    REQUIRE(platform::atomicWrite(tmp / "objects", platform::toUtf8(kFixtures / "symbols.obj") + "\n"));
    REQUIRE(exec::writeExportDefinitions(list, def));
    const std::string text = slurp(tmp / "x.def");
    CHECK(text.starts_with("EXPORTS\n"));
    CHECK(text.contains("\t?plain@@YAHH@Z\n"));
    CHECK_FALSE(text.contains("\tDATA\n"));  // a function named like a keyword would break the file
    CHECK(text.contains("\t??$twice@H@@YAHH@Z\n"));
    CHECK(text.contains("\t?variable@@3HA DATA\n"));
    CHECK_FALSE(text.contains("marked"));  // has __declspec(dllexport)
    const auto before = platform::fileSignature(tmp / "x.def");
    REQUIRE(exec::writeExportDefinitions(list, def));
    CHECK(platform::fileSignature(tmp / "x.def") == before);

    // No exports: the import library must exist all the same.
    REQUIRE(platform::atomicWrite(tmp / "objects", platform::toUtf8(kFixtures / "empty.obj") + "\n"));
    REQUIRE(exec::writeExportDefinitions(list, def));
    CHECK(slurp(tmp / "x.def") == "EXPORTS\n\tcmakeplus_no_exports=_DllMainCRTStartup\n");
}
