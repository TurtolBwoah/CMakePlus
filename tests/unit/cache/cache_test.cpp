// CMake+'s own cache (Doc 7): store, formats, eviction, dependency parsing.
#include "catch_amalgamated.hpp"

#include <cmakeplus/cache/cache.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <filesystem>
#include <fstream>
#include <thread>

using namespace cmakeplus;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const char* name) {
    const fs::path p = fs::path(CMAKEPLUS_TEST_TMP) / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}

}  // namespace

TEST_CASE("cache: blobs are content-addressed and verified on read") {
    cache::Store store(freshDir("store-blobs"));
    auto d = store.putBlob("object bytes");
    REQUIRE(d);
    CHECK(*d == fp::hashBytes("object bytes"));
    CHECK(store.getBlob(*d) == std::string("object bytes"));
    // Storing the same content again is a no-op.
    CHECK(store.putBlob("object bytes").value() == *d);

    // A corrupted blob is never served, and is deleted.
    const std::string hex = d->hex();
    const fs::path file = store.root() / "cas" / hex.substr(0, 2) / hex;
    REQUIRE(fs::exists(file));
    std::ofstream(file, std::ios::binary | std::ios::trunc) << "object bytez";
    CHECK_FALSE(store.getBlob(*d).has_value());
    CHECK_FALSE(fs::exists(file));
    CHECK_FALSE(store.hasBlob(*d));
}

TEST_CASE("cache: action results and manifests round-trip") {
    cache::ActionResult r;
    r.exitCode = 0;
    r.stdoutDigest = fp::hashBytes("warning: x\n");
    r.outputs.push_back({"out/debug/obj/a b.o", fp::hashBytes("o"), 1, false});
    r.outputs.push_back({"out/debug/bin/app\nodd", fp::hashBytes("exe"), 3, true});
    const std::string text = cache::encode(r);
    CHECK(cache::decodeActionResult(text) == r);
    CHECK_FALSE(cache::decodeActionResult("cmakeplus-ac 1\nout zz 1 0 1:a\n").has_value());
    CHECK_FALSE(cache::decodeActionResult("garbage").has_value());
    CHECK_FALSE(cache::decodeActionResult(text.substr(0, text.size() - 5)).has_value());

    std::vector<cache::DepSet> m{{{"inc/a.h", 0, "a.h"}, {"/usr/include/stdio.h", -1, ""}}, {}};
    CHECK(cache::decodeManifest(cache::encode(m)) == m);
    CHECK_FALSE(cache::decodeManifest("cmakeplus-mf 1\nset 2\ndep 0 1:a 1:a\n").has_value());
}

TEST_CASE("cache: a manifest keeps the 8 most recent dependency sets") {
    cache::Store store(freshDir("store-manifest"));
    const auto k1 = fp::hashBytes("k1");
    for (int i = 0; i < 10; ++i) REQUIRE(store.addToManifest(k1, {{std::format("h{}.h", i), -1, ""}}));
    auto sets = store.getManifest(k1);
    REQUIRE(sets.size() == 8);
    CHECK(sets.front().front().path == "h9.h");
    CHECK(sets.back().front().path == "h2.h");
    // Re-adding a known set moves it to the front without duplicating it.
    REQUIRE(store.addToManifest(k1, {{"h5.h", -1, ""}}));
    sets = store.getManifest(k1);
    CHECK(sets.size() == 8);
    CHECK(sets.front().front().path == "h5.h");
}

TEST_CASE("cache: gc evicts least recently used results and their blobs") {
    cache::Store store(freshDir("store-gc"));
    std::vector<fp::Hash256> keys;
    for (int i = 0; i < 4; ++i) {
        const std::string content(10000, static_cast<char>('a' + i));
        auto d = store.putBlob(content);
        REQUIRE(d);
        cache::ActionResult r;
        r.outputs.push_back({std::format("o{}", i), *d, content.size(), false});
        keys.push_back(fp::hashBytes(std::format("key{}", i)));
        REQUIRE(store.putAction(keys.back(), r));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    (void)store.getAction(keys[0]);  // recently used: survives
    const auto before = store.usage();
    CHECK(before.actions == 4);
    CHECK(before.blobs == 4);
    // Room for about two results.
    const auto r = store.gc(25000, std::chrono::seconds(0));
    CHECK(r.entriesRemoved >= 2);
    CHECK(r.bytesAfter <= 25000);
    CHECK(store.getAction(keys[0]).has_value());
    CHECK_FALSE(store.getAction(keys[1]).has_value());
    const auto after = store.usage();
    CHECK(after.blobs == after.actions);  // unreferenced blobs were swept
    // Under the quota: nothing happens.
    CHECK(store.gc(1ull << 30).entriesRemoved == 0);
    REQUIRE(store.clear());
    CHECK(store.usage().bytes == 0);
}

TEST_CASE("cache: sizes") {
    CHECK(cache::parseSize("10G") == 10ull << 30);
    CHECK(cache::parseSize("500M") == 500ull << 20);
    CHECK(cache::parseSize("64KiB") == 64ull << 10);
    CHECK(cache::parseSize("1234") == 1234u);
    CHECK_FALSE(cache::parseSize("big").has_value());
    CHECK_FALSE(cache::parseSize("10X").has_value());
}

TEST_CASE("cache: depfiles and /showIncludes") {
    CHECK(cache::parseDepfile("out/a.o: src/a.cpp inc/a.h \\\n  inc/b\\ c.h \\\r\n /usr/include/x$$.h\n"
                              "inc/a.h:\n") ==
          std::vector<std::string>{"src/a.cpp", "inc/a.h", "inc/b c.h", "/usr/include/x$.h"});
    CHECK(cache::parseDepfile("C:/out/a.obj: C:/src/a.cpp\n") == std::vector<std::string>{"C:/src/a.cpp"});

    std::string rest;
    const auto deps = cache::parseShowIncludes(
        "a.cpp\nNote: including file: C:\\inc\\a.h\r\nNote: including file:  C:\\inc\\b.h\nwarning C4100\n",
        "Note: including file:", &rest);
    CHECK(deps == std::vector<std::string>{"C:\\inc\\a.h", "C:\\inc\\b.h"});
    CHECK(rest == "a.cpp\nwarning C4100\n");
}

TEST_CASE("cache: include search order and resolution constraints") {
    const std::vector<std::string> argv{"g++", "-Iinc", "-isystem", "sys", "-iquote", "q", "-I", "more",
                                        "-c", "a.cpp"};
    CHECK(cache::includeSearchDirs(argv) == std::vector<std::string>{"q", "inc", "more", "sys"});
    CHECK(cache::includeSearchDirs({"cl.exe", "/Iinc", "/external:Iext", "/c", "a.cpp"}) ==
          std::vector<std::string>{"inc", "ext"});

    const std::vector<std::string> dirs{"q", "inc", "more"};
    auto d = cache::describeDep("more/core/x.h", dirs);
    CHECK(d.searchIndex == 2);
    CHECK(d.relName == "core/x.h");
    d = cache::describeDep("/usr/include/stdio.h", dirs);
    CHECK(d.searchIndex == -1);
    CHECK(d.relName.empty());
    // "inc" must not match "include".
    CHECK(cache::describeDep("include/y.h", {"inc"}).searchIndex == -1);
}
