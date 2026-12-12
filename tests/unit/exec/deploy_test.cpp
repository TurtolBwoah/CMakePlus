#include "catch_amalgamated.hpp"

#include <cmakeplus/exec/deploy.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <filesystem>
#include <fstream>

using namespace cmakeplus;
namespace fs = std::filesystem;

namespace {
const fs::path kFixtures = fs::path(CMAKEPLUS_SOURCE_DIR) / "tests" / "unit" / "exec" / "pe";

std::string slurp(const fs::path& p) {
    auto r = platform::readFile(p);
    REQUIRE(r);
    return *r;
}
}  // namespace

TEST_CASE("PE import tables") {
    auto app = exec::readPeImports(slurp(kFixtures / "app.exe"));
    REQUIRE(app);
    CHECK(app->machine == 0x8664);
    CHECK(app->dlls == std::vector<std::string>{"KERNEL32.dll", "foo.dll"});
    auto foo = exec::readPeImports(slurp(kFixtures / "foo.dll"));
    REQUIRE(foo);
    CHECK(foo->dlls == std::vector<std::string>{"Bar.dll"});
    auto bar = exec::readPeImports(slurp(kFixtures / "bar.dll"));
    REQUIRE(bar);
    CHECK(bar->dlls.empty());

    CHECK(exec::readPeImports("").error().code == "E4101");
    CHECK_FALSE(exec::readPeImports("MZ" + std::string(100, '\0')));
    // Truncations of a valid image never crash and never read out of bounds.
    const std::string full = slurp(kFixtures / "app.exe");
    for (std::size_t n = 0; n < full.size(); n += 7) (void)exec::readPeImports(std::string_view(full).substr(0, n));
}

TEST_CASE("DLL deployment: transitive, case-insensitive, incremental") {
    const fs::path tmp = fs::path(CMAKEPLUS_TEST_TMP) / "deploy";
    fs::remove_all(tmp);
    const fs::path bin = tmp / "out" / "bin", pkgBin = tmp / "pkg" / "bin", other = tmp / "other";
    fs::create_directories(bin);
    fs::create_directories(pkgBin);
    fs::create_directories(other);
    fs::copy_file(kFixtures / "app.exe", bin / "app.exe");
    fs::copy_file(kFixtures / "foo.dll", pkgBin / "foo.dll");
    fs::copy_file(kFixtures / "bar.dll", other / "bar.dll");  // imported as "Bar.dll"
    const std::string image = platform::toUtf8(bin / "app.exe");
    const std::string stamp = platform::toUtf8(tmp / "deploy.stamp");
    const std::string depfile = stamp + ".d";
    const std::vector<std::string> dirs{platform::toUtf8(pkgBin), platform::toUtf8(other)};

    auto r = exec::deployDlls(image, dirs, stamp, depfile);
    REQUIRE(r);
    CHECK(r->deployed.size() == 2);
    CHECK(r->copied.size() == 2);
    CHECK(fs::exists(bin / "foo.dll"));
    CHECK(fs::exists(bin / "bar.dll"));
    CHECK(slurp(bin / "foo.dll") == slurp(pkgBin / "foo.dll"));
    const std::string dep = slurp(depfile);
    CHECK(dep.starts_with(stamp + ":"));
    CHECK(dep.find("pkg/bin/foo.dll") != std::string::npos);
    CHECK(dep.find("other/bar.dll") != std::string::npos);
    const auto stampSig = platform::fileSignature(platform::fromUtf8(stamp));

    // Second run: nothing copied, stamp untouched (restat).
    auto again = exec::deployDlls(image, dirs, stamp, depfile);
    REQUIRE(again);
    CHECK(again->copied.empty());
    CHECK(again->deployed.size() == 2);
    CHECK(platform::fileSignature(platform::fromUtf8(stamp)) == stampSig);

    // A changed package DLL is copied again.
    { std::ofstream(pkgBin / "foo.dll", std::ios::app) << "x"; }
    auto changed = exec::deployDlls(image, dirs, stamp, depfile);
    REQUIRE(changed);
    CHECK(changed->copied.size() == 1);
    CHECK(slurp(bin / "foo.dll") == slurp(pkgBin / "foo.dll"));

    // Only the first folder: Bar.dll is not found and left to the loader.
    fs::remove(bin / "bar.dll");
    auto partial = exec::deployDlls(image, {dirs[0]}, stamp, depfile);
    REQUIRE(partial);
    CHECK(partial->deployed.size() == 1);
    CHECK_FALSE(fs::exists(bin / "bar.dll"));

    // A corrupt DLL in the search path is an error that names the file.
    { std::ofstream(pkgBin / "foo.dll", std::ios::trunc) << "not a dll"; }
    fs::remove(bin / "foo.dll");
    auto bad = exec::deployDlls(image, dirs, stamp, depfile);
    REQUIRE_FALSE(bad);
    CHECK(bad.error().code == "E4101");
}
