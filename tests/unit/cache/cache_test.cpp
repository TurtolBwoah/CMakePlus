// Windhover's own cache (Doc 7): store, formats, eviction, dependency parsing.
#include "catch_amalgamated.hpp"

#include <windhover/cache/cache.hpp>
#include <windhover/cache/remote.hpp>
#include <windhover/platform/http.hpp>
#include <windhover/platform/fs.hpp>

#include <filesystem>
#include <fstream>
#include <format>
#include <thread>

using namespace windhover;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const char* name) {
    const fs::path p = fs::path(WINDHOVER_TEST_TMP) / name;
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

TEST_CASE("cache: quarantined rule classes (sampling verifier)") {
    cache::Store store(freshDir("store-quarantine"));
    CHECK_FALSE(store.isQuarantined("g++ -> .o"));
    CHECK(store.quarantined().empty());
    REQUIRE(store.quarantine("g++ -> .o", "/p/out/debug/obj/a.o", "cached", "fresh"));
    CHECK(store.isQuarantined("g++ -> .o"));
    CHECK_FALSE(store.isQuarantined("g++ -> .gch"));
    // The first report is kept.
    REQUIRE(store.quarantine("g++ -> .o", "/p/out/debug/obj/b.o", "x", "y"));
    const auto q = store.quarantined();
    REQUIRE(q.size() == 1);
    CHECK(q[0].ruleClass == "g++ -> .o");
    CHECK(q[0].output == "/p/out/debug/obj/a.o");
    CHECK(platform::readFile(q[0].dir / "cached-a.o") == std::string("cached"));
    CHECK(platform::readFile(q[0].dir / "fresh-a.o") == std::string("fresh"));
    REQUIRE(store.clear());
    CHECK_FALSE(store.isQuarantined("g++ -> .o"));
}

TEST_CASE("cache: action results and manifests round-trip") {
    cache::ActionResult r;
    r.exitCode = 0;
    r.stdoutDigest = fp::hashBytes("warning: x\n");
    r.outputs.push_back({"out/debug/obj/a b.o", fp::hashBytes("o"), 1, false});
    r.outputs.push_back({"out/debug/bin/app\nodd", fp::hashBytes("exe"), 3, true});
    r.outputs.push_back({"small.o", fp::hashBytes(std::string("in\0line", 7)), 7, false, std::string("in\0line", 7)});
    const std::string text = cache::encode(r);
    CHECK(cache::decodeActionResult(text) == r);
    CHECK_FALSE(cache::decodeActionResult("windhover-ac 1\nout zz 1 0 1:a\n").has_value());
    CHECK_FALSE(cache::decodeActionResult("garbage").has_value());
    CHECK_FALSE(cache::decodeActionResult(text.substr(0, text.size() - 5)).has_value());

    std::vector<cache::DepSet> m{{{"inc/a.h", 0, "a.h"}, {"/usr/include/stdio.h", -1, ""}}, {}};
    CHECK(cache::decodeManifest(cache::encode(m)) == m);
    CHECK_FALSE(cache::decodeManifest("windhover-mf 1\nset 2\ndep 0 1:a 1:a\n").has_value());
}

TEST_CASE("cache: small outputs live in the action result") {
    const auto dir = freshDir("store-inline");
    cache::Store store(dir);
    std::string large(60000, '\0');  // incompressible
    std::uint32_t x = 2463534242u;
    for (auto& c : large) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        c = static_cast<char>(x);
    }
    cache::ActionResult r;
    for (const auto& content : {std::string("small"), std::string(50000, 'x'), large}) {
        auto o = store.putOutput(std::format("o{}", r.outputs.size()), content, false);
        REQUIRE(o);
        CHECK(o->digest == fp::hashBytes(content));
        CHECK(o->content.has_value() == (content != large));
        r.outputs.push_back(*o);
    }
    CHECK(store.usage().blobs == 1);
    const auto key = fp::hashBytes("key");
    REQUIRE(store.putAction(key, r));
    auto back = store.getAction(key);
    REQUIRE(back);
    CHECK(store.contentOf(back->outputs[0]) == "small");
    CHECK(store.contentOf(back->outputs[1]) == std::string(50000, 'x'));
    CHECK(store.contentOf(back->outputs[2]) == large);
    // Damaged content is never served.
    back->outputs[0].content = "smell";
    CHECK_FALSE(store.contentOf(back->outputs[0]).has_value());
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

TEST_CASE("cache: blob encoding (raw below 4 KiB, zstd above when smaller)") {
    const std::string small = "tiny";
    CHECK(cache::encodeBlob(small) == std::string("\0tiny", 5));
    const std::string big(100000, 'x');
    const std::string enc = cache::encodeBlob(big);
    CHECK(enc[0] == '\x01');
    CHECK(enc.size() < 1000);
    CHECK(cache::decodeBlob(enc) == big);
    CHECK(cache::decodeBlob(cache::encodeBlob(small)) == small);
    CHECK_FALSE(cache::decodeBlob("").has_value());
    CHECK_FALSE(cache::decodeBlob(std::string_view("\x02" "abc")).has_value());
    std::string torn = enc;
    torn.resize(torn.size() / 2);
    CHECK_FALSE(cache::decodeBlob(torn).has_value());
    // A stored blob round-trips and is compressed on disk.
    const auto dir = freshDir("store-zstd");
    cache::Store store(dir);
    auto d = store.putBlob(big);
    REQUIRE(d);
    CHECK(store.getBlob(*d) == big);
    CHECK(store.usage().bytes < 1000);
}

TEST_CASE("cache: writeBlob writes what putBlob was given, or nothing") {
    const auto dir = freshDir("store-write");
    cache::Store store(dir);
    std::string large(40'000'000, '\0');  // more than one zstd frame
    for (std::size_t i = 0; i < large.size(); i += 7) large[i] = static_cast<char>(i >> 9);
    CHECK(cache::encodeBlob(large)[0] == '\x02');
    CHECK(cache::decodeBlob(cache::encodeBlob(large)) == large);
    const auto out = dir / "new folder" / "out";
    for (const bool raw : {false, true})
        for (const std::string& content : {std::string("tiny"), std::string(100000, 'x'), large}) {
            const auto d = store.putBlob(content, raw);
            REQUIRE(d);
            CHECK(store.hasBlob(*d));
            CHECK(store.getBlob(*d) == content);
            CHECK(store.writeBlob(*d, out, false));
            CHECK(platform::readFile(out).value() == content);
            // Changing the output must not change the cache.
            { std::ofstream(out, std::ios::app | std::ios::binary) << "more"; }
            CHECK(store.getBlob(*d) == content);
            // Damaged: refused and removed, the output stays.
            for (const auto& e : fs::recursive_directory_iterator(dir / "cas"))
                if (e.is_regular_file()) {
                    std::fstream f(e.path(), std::ios::in | std::ios::out | std::ios::binary);
                    f.seekp(static_cast<std::streamoff>(e.file_size() - 2));
                    f << "?!";
                }
            const auto before = platform::readFile(out).value();
            CHECK_FALSE(store.writeBlob(*d, out, false));
            CHECK(platform::readFile(out).value() == before);
            CHECK_FALSE(store.hasBlob(*d));
        }
}

TEST_CASE("cache: gc evicts least recently used results and their blobs") {
    cache::Store store(freshDir("store-gc"));
    std::vector<fp::Hash256> keys;
    for (int i = 0; i < 4; ++i) {
        // Incompressible, so blob sizes on disk stay ~10 KB (zstd would
        // shrink repeated bytes to almost nothing).
        std::string content(10000, '\0');
        std::uint32_t x = 2463534242u + static_cast<std::uint32_t>(i);
        for (auto& c : content) {
            x ^= x << 13, x ^= x >> 17, x ^= x << 5;
            c = static_cast<char>(x);
        }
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
    auto d = cache::describeDep("more/core/x.h", dirs).front();
    CHECK(d.searchIndex == 2);
    CHECK(d.relName == "core/x.h");
    d = cache::describeDep("/usr/include/stdio.h", dirs).front();
    CHECK(d.searchIndex == -1);
    CHECK(d.relName.empty());
    // "inc" must not match "include".
    CHECK(cache::describeDep("include/y.h", {"inc"}).front().searchIndex == -1);
    // Nested folders: it may have been included by either name.
    CHECK(cache::describeDep("a/inc/x.h", {"a", "b", "a/inc"}) ==
          std::vector<cache::DepEntry>{{"a/inc/x.h", 0, "inc/x.h"}, {"a/inc/x.h", 2, "x.h"}});
}

TEST_CASE("cache: SHA-256 test vectors") {
    CHECK(fp::sha256("").hex() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(fp::sha256("abc").hex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(fp::sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").hex() ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(fp::sha256(std::string(1000000, 'a')).hex() ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    // Lengths around the padding boundary.
    CHECK(fp::sha256(std::string(55, 'x')) != fp::sha256(std::string(56, 'x')));
}

TEST_CASE("cache: REAPI ActionResult protobuf") {
    cache::RemoteResult r;
    r.outputs.push_back({"out/debug/obj/app/main.o", {fp::sha256("obj"), 3}, false});
    r.outputs.push_back({"out/debug/bin/app", {fp::sha256("exe"), 3}, true});
    r.outputs.push_back({"out/debug/obj/app/a.d", {fp::sha256("a.o: a.h"), 8}, false, "a.o: a.h"});
    r.stdoutDigest = cache::RemoteDigest{fp::sha256("warning"), 7};
    const std::string bytes = cache::encodeProto(r);
    CHECK(cache::decodeProto(bytes) == r);
    // Field 2 (output_files) comes first, as a length-delimited message.
    CHECK(static_cast<unsigned char>(bytes.front()) == 0x12);
    // Unknown fields (execution_metadata = 9) are skipped.
    std::string extra = bytes + std::string("\x4a\x02\x08\x01", 4);
    CHECK(cache::decodeProto(extra) == r);
    CHECK_FALSE(cache::decodeProto(bytes.substr(0, bytes.size() - 3)).has_value());
    CHECK_FALSE(cache::decodeProto(std::string("\x12\x05\x0a\x01", 4)).has_value());
    cache::RemoteResult failed;
    failed.exitCode = -1;
    CHECK(cache::decodeProto(cache::encodeProto(failed))->exitCode == -1);
    CHECK(cache::manifestKey(fp::hashBytes("k1")) != fp::hashBytes("k1"));
}

TEST_CASE("platform: URLs for the remote cache") {
    auto u = platform::parseUrl("https://cache.example.com:8443/team/a");
    REQUIRE(u);
    CHECK(u->scheme == "https");
    CHECK(u->host == "cache.example.com");
    CHECK(u->port == 8443);
    CHECK(u->path == "/team/a");
    u = platform::parseUrl("http://127.0.0.1");
    REQUIRE(u);
    CHECK(u->port == 80);
    CHECK(u->path == "/");
    u = platform::parseUrl("http://[::1]:9090/x");
    REQUIRE(u);
    CHECK(u->host == "::1");
    CHECK(u->port == 9090);
    CHECK_FALSE(platform::parseUrl("s3://bucket").has_value());
    CHECK_FALSE(platform::parseUrl("http://user:pw@host/").has_value());
    CHECK_FALSE(platform::parseUrl("http://host:99999/").has_value());
    CHECK_FALSE(platform::parseUrl("http:///path").has_value());
}
