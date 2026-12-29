#include <windhover/exec/checksums.hpp>
#include <windhover/exec/objects.hpp>

#include <catch_amalgamated.hpp>

#include <string>
#include <utility>
#include <vector>

using namespace windhover;

namespace {

std::string le(std::uint32_t v, int bytes = 4) {
    std::string s;
    for (int i = 0; i < bytes; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF);
    return s;
}

std::string padded(std::string s) {
    s.resize((s.size() + 3) & ~std::size_t{3});
    return s;
}

std::string part(std::uint32_t kind, const std::string& data) {
    std::string s = le(kind);
    s += le(static_cast<std::uint32_t>(data.size()));
    s += padded(data);
    return s;
}

std::string coff(const std::vector<std::pair<std::string, std::string>>& sections) {
    std::string d = le(0x8664, 2);
    d += le(static_cast<std::uint32_t>(sections.size()), 2);
    d += le(0) + le(0) + le(0) + le(0, 2) + le(0, 2);
    std::size_t at = d.size() + 40 * sections.size();
    std::string data;
    for (const auto& [name, bytes] : sections) {
        std::string header = name;
        header.resize(8);
        header += le(0) + le(0) + le(static_cast<std::uint32_t>(bytes.size())) + le(static_cast<std::uint32_t>(at));
        header.resize(40);
        d += header;
        data += bytes;
        at += bytes.size();
    }
    d += data;
    return d;
}

const std::string kHash(32, 'h');

// An object as cl /Z7 /Yu /d1trimfile makes it: one name in the project, one outside.
std::string object(std::uint32_t signature, const std::string& pch, const std::string& code = "code") {
    std::string files = le(1);
    files += std::string("\x20\x03", 2) + kHash + std::string(2, '\0');
    files += le(11) + std::string("\x20\x03", 2) + kHash + std::string(2, '\0');
    std::string name = le(0x1101, 2);
    name += le(signature);
    name += std::string("D:\\one\\a.obj\0", 13);
    std::string debug = le(4);
    debug += part(0xF1, le(static_cast<std::uint32_t>(name.size()), 2) + name);
    debug += part(0xF3, std::string("\0src\\a.cpp\0C:\\sdk\\s.h\0", 22));
    debug += part(0xF4, files);
    std::string record = le(0x1509, 2);
    record += le(0x1000) + le(7) + le(signature) + pch + '\0';
    while ((record.size() + 2) % 4 != 0) record += static_cast<char>(0xF0 | (4 - (record.size() + 2) % 4));
    std::string types = le(4);
    types += le(static_cast<std::uint32_t>(record.size()), 2) + record + "\x02\x00\x99\x99";
    return coff({{".text", code}, {".debug$S", debug}, {".debug$T", types}});
}

}  // namespace

TEST_CASE("localObject makes file names absolute and finds this folder's precompiled header") {
    const std::string made = object(5, "D:\\one\\out\\pch\\windhover_pch.obj");
    const auto local = exec::localObject(made, "E:/two/b", "out/x/a.obj", "E:/two/b/out/pch");
    REQUIRE(local);
    std::vector<std::string> sums;
    CHECK((exec::sourceChecksums(*local, "E:/two/b/src/a.cpp", sums) && sums == std::vector{kHash}));
    sums.clear();
    CHECK((exec::sourceChecksums(*local, "C:/sdk/s.h", sums) && sums == std::vector{kHash}));
    CHECK(local->find("E:\\two\\b\\out\\pch\\windhover_pch.obj") != std::string::npos);
    CHECK(local->contains(std::string("E:\\two\\b\\out\\x\\a.obj\0", 22)));
    CHECK(exec::sameCode(made, *local));
    // What follows the longer own name moves, and the relocation with it.
    std::string moving = made;
    const auto put = [&](std::size_t at, const std::string& bytes) { moving.replace(at, bytes.size(), bytes); };
    put(20 + 40 + 24, le(static_cast<std::uint32_t>(moving.size())));
    put(20 + 40 + 32, le(2, 2));
    moving += le(8) + std::string(6, 'r') + le(40) + std::string(6, 'r');
    const auto moved = exec::localObject(moving, "E:/two/b", "out/x/a.obj");
    REQUIRE(moved);
    CHECK(moved->contains(le(8) + "rrrrrr" + le(48) + "rrrrrr"));
    // Once is enough.
    CHECK_FALSE(exec::localObject(*local, "E:/two/b", "out/x/a.obj", "E:/two/b/out/pch"));
    CHECK_FALSE(exec::localObject("no object", "E:/two/b", "a.obj"));
    // Cut short anywhere: no crash.
    for (std::size_t n = 0; n < made.size(); ++n) {
        std::string cut = made.substr(0, n);
        (void)exec::localObject(cut, "E:/two/b", "out/x/a.obj", "E:/two/b/out/pch");
        (void)exec::sameCode(cut, made);
        exec::signObject(cut, 9);
        CHECK(cut.size() == n);
    }
}

TEST_CASE("signObject replaces the signature of a precompiled header") {
    std::string user = object(5, "p.obj");
    exec::signObject(user, 77);
    CHECK(user == object(77, "p.obj"));
    // The header's own object: its types end with the signature. Without one nothing changes.
    const auto header = [](std::uint32_t signature) {
        std::string types = le(4);
        types += std::string("\x02\x00\x99\x99", 4) + le(6, 2) + le(0x14, 2) + le(signature);
        return coff({{".debug$P", types}});
    };
    std::string own = header(5);
    exec::signObject(own, 77);
    CHECK(own == header(77));
    std::string plain = object(0, "p.obj");
    exec::signObject(plain, 0);
    CHECK(plain == object(0, "p.obj"));
    // The symbol named after the header's object, in directives and as a string.
    std::string symbols = "-INCLUDE:__@@_PchSym_@00@UkGUlmvUlfgUkxsOlyq@4B2008FD98C1DD4 /X";
    symbols += std::string("\0__@@_PchSym_@00@UkGUlmvUlfgUkxsOlyq@4B2008FD98C1DD4\0x", 55);
    const auto size = symbols.size();
    exec::signObject(symbols, 0xAB);
    CHECK(symbols.size() == size);
    CHECK(symbols.starts_with("-INCLUDE:__@@_PchSym_@kestrel@000000ab "));
    CHECK(symbols.contains(std::string("\0__@@_PchSym_@kestrel@000000ab\0", 31)));
}

TEST_CASE("the length of the header's path does not show in an object that was signed") {
    const auto user = [](const std::string& path) {
        std::string s = coff({{".drectve", "-A /INCLUDE:__@@_PchSym_@00@" + path + "@4B20 /DEFAULTLIB:x "}, {".text", "code"}});
        exec::signObject(s, 7);
        return s;
    };
    CHECK(exec::sameCode(user("UkGUlmvUlfgUkxsOlyq"), user("UkGUwvvkviUgdlUlfgUkxsOlyq")));
    CHECK(user("UkGUlmvUlfgUkxsOlyq").contains("-A /INCLUDE:__@@_PchSym_@kestrel@00000007 /DEFAULTLIB:x "));
}

TEST_CASE("sameCode looks at code, not at debug info") {
    CHECK(exec::sameCode(object(1, "a.obj"), object(2, "b.obj")));
    CHECK_FALSE(exec::sameCode(object(1, "a.obj"), object(1, "a.obj", "kode")));
    CHECK_FALSE(exec::sameCode("x", "x"));
}
