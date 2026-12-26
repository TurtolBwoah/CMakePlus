#include "catch_amalgamated.hpp"

#include <cmakeplus/model/glob.hpp>

#include <filesystem>
#include <fstream>

using namespace cmakeplus::model;
namespace fs = std::filesystem;

TEST_CASE("globMatch") {
    CHECK(globMatch("src/*.cpp", "src/a.cpp", false));
    CHECK_FALSE(globMatch("src/*.cpp", "src/sub/a.cpp", false));
    CHECK(globMatch("src/**/*.cpp", "src/a.cpp", false));
    CHECK(globMatch("src/**/*.cpp", "src/x/y/a.cpp", false));
    CHECK(globMatch("**/*.cpp", "a.cpp", false));
    CHECK(globMatch("src/?.cpp", "src/a.cpp", false));
    CHECK_FALSE(globMatch("src/?.cpp", "src/ab.cpp", false));
    CHECK(globMatch("src/**", "src/x/y", false));
    CHECK(globMatch("src/*_test.cpp", "src/foo_test.cpp", false));
    CHECK_FALSE(globMatch("src/*.cpp", "SRC/A.CPP", false));
    CHECK(globMatch("src/*.cpp", "SRC/A.CPP", true));
    CHECK(globMatch("a/**/b/**/c.cpp", "a/x/b/y/z/c.cpp", false));
    CHECK_FALSE(globMatch("a/**/b/c.cpp", "a/x/c.cpp", false));
}

TEST_CASE("default excludes") {
    CHECK(isDefaultExcluded("a.cpp~"));
    CHECK(isDefaultExcluded(".#a.cpp"));
    CHECK(isDefaultExcluded("#a.cpp#"));
    CHECK(isDefaultExcluded(".a.cpp.swp"));
    CHECK(isDefaultExcluded("4913"));
    CHECK_FALSE(isDefaultExcluded("a.cpp"));
}

TEST_CASE("expandGlob walks, sorts and prunes") {
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "glob";
    fs::remove_all(root);
    for (const char* f : {"src/b.cpp", "src/a.cpp", "src/a.cpp~", "src/sub/c.cpp", "src/sub/deep/d.cpp",
                          "src/.hidden/e.cpp", "out/debug/gen.cpp", "src/readme.md"}) {
        fs::create_directories((root / f).parent_path());
        std::ofstream(root / f) << "x";
    }
    GlobOptions opts;
    auto r = expandGlob(root, "src/**/*.cpp", opts);
    CHECK(r.files == std::vector<std::string>{"src/a.cpp", "src/b.cpp", "src/sub/c.cpp", "src/sub/deep/d.cpp"});
    CHECK(r.directories == std::vector<std::string>{"src", "src/sub", "src/sub/deep"});

    auto flat = expandGlob(root, "src/*.cpp", opts);
    CHECK(flat.files == std::vector<std::string>{"src/a.cpp", "src/b.cpp"});
    CHECK(flat.directories == std::vector<std::string>{"src"});

    // `**` from the root never enters out/ (build outputs) or hidden directories.
    auto all = expandGlob(root, "**/*.cpp", opts);
    CHECK(std::ranges::find(all.files, "out/debug/gen.cpp") == all.files.end());
    CHECK(all.files.size() == 4);

    auto literal = expandGlob(root, "src/a.cpp", opts);
    CHECK(literal.files == std::vector<std::string>{"src/a.cpp"});
    CHECK(expandGlob(root, "src/missing.cpp", opts).files.empty());
    CHECK(expandGlob(root, "nowhere/*.cpp", opts).files.empty());

    // Shared listings: the same answers, from one reading of each folder.
    DirListings listings;
    for (int i = 0; i < 2; ++i) {
        const auto again = expandGlob(root, "src/**/*.cpp", opts, &listings);
        CHECK(again.files == r.files);
        CHECK(again.directories == r.directories);
        fs::remove(root / "src/sub/c.cpp");
    }
    CHECK(expandGlob(root, "src/*/*.cpp", opts).files.empty());
}
