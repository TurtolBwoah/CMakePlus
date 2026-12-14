#include "catch_amalgamated.hpp"

#include <cmakeplus/exec/prepass.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace cmakeplus;
namespace fs = std::filesystem;

namespace {

void u32(std::string& out, std::uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); }

void pathRecord(std::string& out, std::string_view path, std::uint32_t id) {
    const std::size_t padding = (4 - path.size() % 4) % 4;
    u32(out, static_cast<std::uint32_t>(path.size() + padding + 4));
    out += path;
    out.append(padding, '\0');
    u32(out, ~id);
}

void depsRecord(std::string& out, std::uint32_t outId, std::initializer_list<std::uint32_t> ids) {
    u32(out, 0x80000000u | static_cast<std::uint32_t>(12 + 4 * ids.size()));
    u32(out, outId);
    u32(out, 123);  // mtime low
    u32(out, 0);    // mtime high
    for (auto id : ids) u32(out, id);
}

}  // namespace

TEST_CASE("readNinjaDeps parses version 4 logs; later records win; truncation is tolerated") {
    std::string log = "# ninjadeps\n";
    u32(log, 4);
    pathRecord(log, "out/a.o", 0);
    pathRecord(log, "src/a.cpp", 1);
    pathRecord(log, "include/a.h", 2);
    depsRecord(log, 0, {1});
    depsRecord(log, 0, {1, 2});
    pathRecord(log, "out/b.o", 3);
    depsRecord(log, 3, {2});
    const fs::path file = fs::path(CMAKEPLUS_TEST_TMP) / "deps" / ".ninja_deps";
    fs::create_directories(file.parent_path());
    REQUIRE(platform::atomicWrite(file, log));
    auto deps = exec::readNinjaDeps(platform::toUtf8(file));
    REQUIRE(deps.size() == 2);
    CHECK(deps["out/a.o"] == std::vector<std::string>{"src/a.cpp", "include/a.h"});
    CHECK(deps["out/b.o"] == std::vector<std::string>{"include/a.h"});

    // A torn tail (crash while appending) keeps everything before it.
    REQUIRE(platform::atomicWrite(file, log.substr(0, log.size() - 3)));
    deps = exec::readNinjaDeps(platform::toUtf8(file));
    CHECK(deps.size() == 1);
    CHECK(deps.contains("out/a.o"));

    // Another version or garbage: nothing.
    std::string other = log;
    other[12] = 3;
    REQUIRE(platform::atomicWrite(file, other));
    CHECK(exec::readNinjaDeps(platform::toUtf8(file)).empty());
    CHECK(exec::readNinjaDeps(platform::toUtf8(file.parent_path() / "missing")).empty());
}

TEST_CASE("fileSignature sees a content change even when the mtime is put back") {
    const fs::path f = fs::path(CMAKEPLUS_TEST_TMP) / "sig" / "a.txt";
    fs::create_directories(f.parent_path());
    std::ofstream(f) << "one";
    const auto before = platform::fileSignature(f);
    REQUIRE(before.exists);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto mtime = fs::last_write_time(f);
    std::ofstream(f) << "two";
    fs::last_write_time(f, mtime);
    const auto after = platform::fileSignature(f);
    CHECK(after.mtimeNs == before.mtimeNs);
    CHECK(after != before);  // the change time moved
    CHECK_FALSE(platform::fileSignature(f.parent_path() / "missing").exists);
}
