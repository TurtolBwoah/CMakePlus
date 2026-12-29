#include <windhover/exec/checksums.hpp>
#include <windhover/fp/hash.hpp>

#include <catch_amalgamated.hpp>

#include <string>

using namespace windhover;

namespace {

std::string le(std::uint32_t v, int bytes = 4) {
    std::string s;
    for (int i = 0; i < bytes; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF);
    return s;
}

// A COFF object whose debug info lists `C:\p\a.h` and `C:\p\b.cpp`.
std::string object(const std::string& hashA, const std::string& hashB, char kind = 3) {
    const std::string strings = std::string("\0C:\\p\\a.h\0C:\\p\\b.cpp\0", 21) + std::string(3, '\0');
    auto entry = [&](std::uint32_t name, const std::string& hash) {
        std::string e = le(name) + static_cast<char>(hash.size()) + kind + hash;
        e.resize((e.size() + 3) & ~std::size_t{3});
        return e;
    };
    const std::string list = entry(1, hashA) + entry(10, hashB);
    const std::string section = le(4) + le(0xF4) + le(static_cast<std::uint32_t>(list.size())) + list + le(0xF3) + le(21) + strings;
    std::string d = le(0x8664, 2) + le(1, 2) + le(0) + le(0) + le(0) + le(0, 2) + le(0, 2);
    d += ".debug$S" + le(0) + le(0) + le(static_cast<std::uint32_t>(section.size())) + le(60) + le(0) + le(0) + le(0) + le(0);
    return d + section;
}

}  // namespace

TEST_CASE("sourceChecksums reads the entries of one file") {
    const std::string a(32, 'a'), b(32, 'b');
    std::vector<std::string> out;
    REQUIRE(exec::sourceChecksums(object(a, b), "C:/P/a.h", out));
    CHECK(out == std::vector{a});
    out.clear();
    REQUIRE(exec::sourceChecksums(object(a, b), "C:/p/other.h", out));
    CHECK(out.empty());
    // MD5, and files that are no object.
    CHECK_FALSE(exec::sourceChecksums(object(std::string(16, 'a'), b, 1), "C:/p/a.h", out));
    CHECK_FALSE(exec::sourceChecksums("hello", "C:/p/a.h", out));
    CHECK_FALSE(exec::sourceChecksums("", "C:/p/a.h", out));
    // Cut short anywhere: no crash.
    const std::string whole = object(a, b);
    for (std::size_t n = 0; n < whole.size(); ++n) {
        out.clear();
        (void)exec::sourceChecksums(std::string_view(whole).substr(0, n), "C:/p/a.h", out);
    }
}

TEST_CASE("findChecksum finds a checksum that a PDB stream splits") {
    std::string hash;
    for (int i = 0; i < 32; ++i) hash += static_cast<char>('A' + i);
    constexpr std::size_t kBlock = 512;
    // Blocks: 0 superblock, 3 directory map, 4 directory, 6 then 5: the stream.
    std::string d(8 * kBlock, '\0');
    d.replace(0, 32, std::string("Microsoft C/C++ MSF 7.00\r\n\x1a\x44\x53\0\0\0", 32));
    auto put = [&](std::size_t at, const std::string& s) { d.replace(at, s.size(), s); };
    put(32, le(kBlock) + le(1) + le(8) + le(16) + le(0) + le(3));
    put(3 * kBlock, le(4));
    put(4 * kBlock, le(1) + le(2 * kBlock) + le(6) + le(5));
    put(7 * kBlock - 10, hash.substr(0, 10));
    put(5 * kBlock, hash.substr(10));
    put(5 * kBlock + 100, hash);  // and a whole one
    const auto pieces = exec::findChecksum(d, hash);
    REQUIRE(pieces.size() == 3);
    std::string joined;
    for (const auto& p : pieces) {
        CHECK(d.substr(p.at, p.size) == hash.substr(p.from, p.size));
        joined += d.substr(p.at, p.size);
    }
    CHECK(joined == hash + hash);
    // Damaged directories: no crash, whole ones still found.
    for (std::size_t at = 32; at < 56; at += 4) {
        std::string bad = d;
        bad.replace(at, 4, le(0x7FFFFFFF));
        CHECK_FALSE(exec::findChecksum(bad, hash).empty());
    }
}

TEST_CASE("patchInterface writes a source's checksum and line count, and the file's own checksum") {
    const auto sha = [](std::string_view t) {
        const auto h = fp::sha256(t);
        return std::string(reinterpret_cast<const char*>(h.bytes.data()), 32);
    };
    // Two files, 14 and 22; their tables after the names of the tables.
    const auto ifc = [&](std::uint32_t lines, const std::string& hash) {
        const std::string names(".msvc.trait.file-hash\0.msvc.trait.file-boundary", 22 + 26);  // with the last zero
        const std::uint32_t start = 36 + 40, hashes = start + static_cast<std::uint32_t>(names.size()), ends = hashes + 80, toc = ends + 24;
        std::string rest = le(0) + le(0) + le(start) + le(static_cast<std::uint32_t>(names.size())) + le(0) + le(0) + le(0) + le(toc) + le(2) + le(0);
        rest += names;
        rest += le(22) + std::string(32, 'z') + le(3) + le(14) + hash + le(3);
        rest += le(14) + le(0) + le(lines + 1) + le(22) + le(0) + le(100);
        rest += le(0) + le(hashes) + le(2) + le(40) + le(22) + le(ends) + le(2) + le(12);
        return "\x54\x51\x45\x1A" + sha(rest) + rest;
    };
    const std::string a(32, 'a'), b(32, 'b');
    CHECK(exec::patchInterface(ifc(5, a), {{a, b, 5, 7}}) == ifc(7, b));
    CHECK(exec::patchInterface(ifc(5, b), {{a, b, 5, 7}}) == ifc(5, b));
    CHECK_FALSE(exec::patchInterface(ifc(9, a), {{a, b, 5, 7}}));
    std::string damaged = ifc(5, a);
    damaged.back() = '?';
    CHECK_FALSE(exec::patchInterface(damaged, {{a, b, 5, 7}}));
}
