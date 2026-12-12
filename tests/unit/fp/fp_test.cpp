#include "catch_amalgamated.hpp"

#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/fp/path.hpp>

#include <random>

using namespace cmakeplus::fp;

TEST_CASE("BLAKE3 known-answer vectors") {
    CHECK(hashBytes("").hex() == "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
    CHECK(hashBytes("abc").hex() == "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85");
}

TEST_CASE("Hash256 hex round trip") {
    const Hash256 h = hashBytes("x");
    CHECK(Hash256::fromHex(h.hex()) == h);
    CHECK(h.hexPrefix(8) == h.hex().substr(0, 8));
    CHECK_FALSE(Hash256::fromHex("zz").has_value());
}

TEST_CASE("Hasher field framing prevents concatenation collisions") {
    const auto h1 = Hasher().field("t", "ab").field("t", "c").finish();
    const auto h2 = Hasher().field("t", "a").field("t", "bc").finish();
    CHECK(h1 != h2);
    const auto h3 = Hasher().field("a", "b").finish();
    const auto h4 = Hasher().field("ab", "").finish();
    CHECK(h3 != h4);
    // Deterministic.
    CHECK(Hasher().field("x", std::uint64_t{7}).finish() == Hasher().field("x", std::uint64_t{7}).finish());
}

TEST_CASE("normalizePath") {
    CHECK(normalizePath("a/b/../c") == "a/c");
    CHECK(normalizePath("a\\b\\.\\c\\") == "a/b/c");
    CHECK(normalizePath("./a//b") == "a/b");
    CHECK(normalizePath("../a") == "../a");
    CHECK(normalizePath("a/../..") == "..");
    CHECK(normalizePath("/a/../../b") == "/b");
    CHECK(normalizePath("C:\\Users\\..\\x") == "C:/x");
    CHECK(normalizePath("c:/") == "c:/");
    CHECK(normalizePath("\\\\server\\share\\dir\\..\\f") == "//server/share/f");
    CHECK(normalizePath("") == ".");
    CHECK(normalizePath(".") == ".");
    CHECK(normalizePath("Mixed/Case") == "Mixed/Case");
}

TEST_CASE("isAbsolutePath, joinPath, relativeTo") {
    CHECK(isAbsolutePath("/x"));
    CHECK(isAbsolutePath("C:/x"));
    CHECK(isAbsolutePath("C:\\x"));
    CHECK_FALSE(isAbsolutePath("C:x"));
    CHECK_FALSE(isAbsolutePath("x/y"));
    CHECK(joinPath("/root/p", "src/../a.cpp") == "/root/p/a.cpp");
    CHECK(joinPath("/root", "/abs") == "/abs");
    CHECK(relativeTo("/root/p/a/b.cpp", "/root/p", false) == "a/b.cpp");
    CHECK(relativeTo("/root/px/a", "/root/p", false) == "/root/px/a");
    CHECK(relativeTo("C:/Root/A.cpp", "c:/root", true) == "A.cpp");
    CHECK(relativeTo("C:/Root/A.cpp", "c:/root", false) == "C:/Root/A.cpp");
}

TEST_CASE("PathTable interns normalized paths") {
    PathTable t(true);
    const auto a = t.intern("C:/Src/a.cpp");
    const auto b = t.intern("c:\\src\\x\\..\\A.CPP");
    CHECK(a == b);
    CHECK(t.str(a) == "C:/Src/a.cpp");  // first spelling wins
    CHECK(t.find("c:/src/a.cpp") == a);
    CHECK_FALSE(t.find("c:/src/b.cpp").valid());
    PathTable cs(false);
    CHECK(cs.intern("A") != cs.intern("a"));
}

TEST_CASE("property: normalizePath is idempotent and separator-agnostic") {
    std::mt19937 rng(12345);
    const char* segs[] = {"a", "b", "..", ".", "", "dir", "x.cpp", "C:", "\xC3\xA6"};
    for (int iter = 0; iter < 2000; ++iter) {
        std::string p;
        const int n = 1 + static_cast<int>(rng() % 7);
        if (rng() % 4 == 0) p = "/";
        for (int i = 0; i < n; ++i) {
            if (i) p += (rng() % 2) ? "/" : "\\";
            p += segs[rng() % std::size(segs)];
        }
        const std::string once = normalizePath(p);
        INFO(p);
        CHECK(normalizePath(once) == once);
        std::string swapped = p;
        for (char& c : swapped)
            if (c == '\\') c = '/';
        CHECK(normalizePath(swapped) == once);
        CHECK(once.find('\\') == std::string::npos);
    }
}

TEST_CASE("mapRoot replaces the root only where a path component ends") {
    using cmakeplus::fp::mapRoot;
    CHECK(mapRoot("/w/a/src/x.cpp", "/w/a", "$SRC") == "$SRC/src/x.cpp");
    CHECK(mapRoot("-ffile-prefix-map=/w/a=.", "/w/a", "$SRC") == "-ffile-prefix-map=$SRC=.");
    CHECK(mapRoot("/w/a", "/w/a", "$SRC") == "$SRC");
    CHECK(mapRoot("/w/ab/x /w/a/y", "/w/a", "$SRC") == "/w/ab/x $SRC/y");  // /w/ab is another folder
    CHECK(mapRoot("o.o: /w/a/s.cpp \\\n /w/a/h.h\n", "/w/a", "$SRC") == "o.o: $SRC/s.cpp \\\n $SRC/h.h\n");
    CHECK(mapRoot("$SRC/h.h", "$SRC", "/other/b") == "/other/b/h.h");
    CHECK(mapRoot("C:\\w\\a\\x.cpp", "C:\\w\\a", "$SRC") == "$SRC\\x.cpp");
    CHECK(mapRoot("unchanged", "", "$SRC") == "unchanged");
}
