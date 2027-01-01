#include "catch_amalgamated.hpp"

#include <windhover/model/project_pch.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace windhover;
using namespace windhover::model;
namespace fs = std::filesystem;
using Kind = HeaderScan::Kind;

namespace {

const ScanTarget kLinux{.clang = true, .arch = "x64"};
const ScanTarget kWindows{.windows = true, .msvc = true, .arch = "x64"};

std::vector<std::string> includes(const HeaderScan& s, bool sureOnly = false) {
    std::vector<std::string> v;
    for (const auto& i : s.items)
        if (i.kind == Kind::Include && (i.sure || !sureOnly)) v.push_back(i.name);
    return v;
}
using Names = std::vector<std::string>;

// A header worth precompiling: `bytes` of code behind an include guard.
std::string bigHeader(const std::string& name, std::size_t bytes = 1'000'000) {
    std::string s = "#pragma once\n";
    for (std::size_t i = 0; s.size() < bytes; ++i) s += "inline int " + name + std::to_string(i) + "(){return 1;}\n";
    return s;
}

// A project of one target with the given files; sources are the *.cpp.
struct Project {
    fs::path root;
    std::unique_ptr<toolchain::Toolchain> tc;
    ProjectModel pm;
    ProjectPchState state;
    fs::path scans;  // keeps what is read in system headers

    // `msvc`: for Windows, with the files in sdk/ as its system headers.
    Project(const char* name, const std::map<std::string, std::string>& files, bool msvc = false, bool clang = false) {
        root = fs::path(WINDHOVER_TEST_TMP) / name;
        if (msvc) {
            toolchain::MsvcInstall mi;
            mi.clPath = "cl.exe";
            mi.env = {{"INCLUDE", path("sdk") + ";"}};
            tc = toolchain::makeMsvc(mi);
        } else {
            toolchain::GccInstall gi;
            if (clang) gi.family = toolchain::Family::Clang;
            gi.cc = "gcc";
            gi.cxx = "g++";
            gi.ar = "ar";
            gi.version = "13.3.0";
            gi.targetTriple = "x86_64-linux-gnu";
            gi.includeDirs = {path("sys")};
            tc = toolchain::makeGcc(gi);
        }
        fs::remove_all(root);
        for (const auto& [f, text] : files) put(f, text);
        pm.root = root;
        Target t;
        t.name = "t";
        t.projectPch = true;
        t.pch = Target::Pch{};  // not emplace(): clang sees Pch as not default-constructible (nested, with a default member initializer)
        t.pch->stdHeaders = {"vector"};
        for (const auto& [f, text] : files)
            if (f.ends_with(".cpp")) {
                auto& src = t.sources.emplace_back();
                src.path = path(f);
                src.language = toolchain::Language::Cxx;
            }
        pm.targets.push_back(std::move(t));
    }
    void put(const std::string& f, const std::string& text) {
        fs::create_directories((root / f).parent_path());
        std::ofstream(root / f, std::ios::binary) << text;
    }
    std::string path(const std::string& f) const { return (root / f).generic_string(); }
    void choose(const std::set<std::string>& unsafe = {}) {
        pm.projectPchs.clear();
        for (auto& s : pm.targets[0].sources) s.projectPch.reset();
        chooseProjectPchs(pm, *tc, unsafe, state, scans);
    }
    // The headers (without the folder) that the source `f` gets precompiled.
    Names rootsFor(const std::string& f) const {
        const auto& s = *std::ranges::find(pm.targets[0].sources, path(f), &SourceFile::path);
        Names v;
        if (s.projectPch)
            for (const auto& r : pm.projectPchs[*s.projectPch].roots) v.push_back(r.substr(path("").size()));
        return v;
    }
};

std::map<std::string, std::string> sources(int n, const std::string& text) {
    std::map<std::string, std::string> f;
    for (int i = 0; i < n; ++i) f["s" + std::to_string(i) + ".cpp"] = text;
    return f;
}

}  // namespace

TEST_CASE("scanHeader: includes that are read for certain", "[project_pch]") {
    const std::string_view text =
        "#include \"a.h\"\n"
        "// #include \"comment.h\"\n"
        "/* #include \"comment2.h\"\n */ #include <b.h>\n"
        "const char* s = \"\\\"\"; const char* r = R\"x(\n#include \"raw.h\"\n)x\";\n"
        "#ifdef _WIN32\n#include \"win.h\"\n#elif defined(__linux__) && !defined(_WIN32)\n#include \"linux.h\"\n#else\n#include \"other.h\"\n#endif\n"
        "#if MAYBE\n#include \"maybe.h\"\n#else\n#include \"maybe_not.h\"\n#endif\n"
        "extern \"C\" {\n#include \"c.h\"\n}\n"
        "#include \"last.h\"\n";
    const auto s = scanHeader(text, kLinux);
    CHECK(includes(s) == Names{"a.h", "b.h", "linux.h", "maybe.h", "maybe_not.h", "c.h", "last.h"});
    CHECK(includes(s, true) == Names{"a.h", "b.h", "linux.h", "last.h"});
    CHECK(includes(scanHeader(text, kWindows), true) == Names{"a.h", "b.h", "win.h", "last.h"});
    // Each branch opens the same brace.
    const std::string_view braces = "void f() {\n#ifdef A\n  if (a) {\n#elif defined(B)\n  if (b) {\n#else\n  if (c) {\n#endif\n}}\n#include \"after.h\"\n";
    CHECK(includes(scanHeader(braces, kLinux), true) == Names{"after.h"});
    CHECK(includes(scanHeader("#ifdef A\nnamespace a {\n#endif\n#include \"in.h\"\n#ifdef A\n}\n#endif\n#include \"after.h\"\n", kLinux), true) == Names{"after.h"});
}

TEST_CASE("scanHeader: include guards", "[project_pch]") {
    CHECK(scanHeader("// c\n#pragma once\nint a;\n", kLinux).guarded);
    const auto s = scanHeader("/* c */\n#ifndef A_H\n#define A_H\n#include \"b.h\"\nint a;\n#endif  // A_H\n", kLinux);
    CHECK(s.guarded);
    CHECK(includes(s, true) == Names{"b.h"});
    CHECK(s.items.size() == 1);  // the guard is no macro of interest
    CHECK(scanHeader("#if !defined(A_H)\n#define A_H\nint a;\n#endif\n", kLinux).guarded);
    CHECK_FALSE(scanHeader("#ifndef A_H\n#define A_H\nint a;\n#endif\nint b;\n", kLinux).guarded);
    CHECK_FALSE(scanHeader("#ifndef A_H\n#define B_H\nint a;\n#endif\n", kLinux).guarded);
    CHECK_FALSE(scanHeader("int a;\n", kLinux).guarded);
    // A first #ifndef that is no guard is a condition.
    const auto c = scanHeader("#pragma once\n#ifndef NO_B\n#include \"b.h\"\n#endif\n", kLinux);
    CHECK(includes(c) == Names{"b.h"});
    CHECK(includes(c, true).empty());
    CHECK(std::ranges::binary_search(c.identifiers, macroId("NO_B")));
}

TEST_CASE("scanHeader: macros, identifiers and the fingerprint", "[project_pch]") {
    const auto s = scanHeader("#define A(x) B\n#undef C\n#if D > 1\n#endif\n#pragma pack(1)\nint e = 0xF1; // G\n", kLinux);
    REQUIRE(s.items.size() == 3);
    CHECK(s.items[0].kind == Kind::Define);
    CHECK(s.items[0].name == "A");
    CHECK(s.items[1].kind == Kind::Undef);
    CHECK(s.items[2].kind == Kind::Pack);
    const auto reads = [&](std::string_view n) { return std::ranges::binary_search(s.identifiers, macroId(n)); };
    CHECK(reads("B"));
    CHECK(reads("D"));
    CHECK(reads("e"));
    CHECK_FALSE(reads("G"));
    // Code may change without a new choice; an include or a macro may not.
    const auto print = [](std::string_view t) { return scanFingerprint(scanHeader(t, kLinux)); };
    CHECK(print("#include \"a.h\"\nint a;\n") == print("// c\n#include \"a.h\"\nint a; int b;\n"));
    CHECK(print("#include \"a.h\"\n") != print("#include \"b.h\"\n"));
    CHECK(print("#define A 1\n") != print("#define B 1\n"));
}

TEST_CASE("scanHeader: #undef before use", "[project_pch]") {
    const auto reads = [](std::string_view text) { return std::ranges::binary_search(scanHeader(text, kLinux).identifiers, macroId("A")); };
    CHECK_FALSE(reads("#undef A\nint A;\n"));
    CHECK_FALSE(reads("#ifdef A\n#  undef A\n#endif\nint A;\n"));
    CHECK(reads("int A;\n#undef A\n"));
    CHECK(reads("#undef A\n#include \"b.h\"\nint A;\n"));
    CHECK(reads("#ifdef B\n#undef A\n#endif\nint A;\n"));
    CHECK(reads("#ifdef A\n#undef A\nint b;\n#endif\nint A;\n"));
}

TEST_CASE("chooseProjectPchs precompiles what all sources include", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\nint x;\n");
    files["big.h"] = "#pragma once\n#include \"inner.h\"\n";
    files["inner.h"] = bigHeader("f");
    files["alone.cpp"] = "int y;\n";
    files["s0.cpp"] = "#ifdef OPTION\n#include \"big.h\"\n#endif\n";  // not for certain
    Project p("pch_choose", files);
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 1);
    CHECK(p.pm.projectPchs[0].stdHeaders == Names{"vector"});
    CHECK(p.rootsFor("s1.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("alone.cpp").empty());
    CHECK(p.rootsFor("s0.cpp").empty());

    // The choice is kept and survives the state file.
    const auto text = p.state.serialize();
    CHECK(ProjectPchState::parse(text) == p.state);
    CHECK(ProjectPchState::parse(text.substr(0, text.size() - 5)) == ProjectPchState());
    const auto name = p.pm.projectPchs[0].name;
    p.choose({p.path("s1.cpp")});
    CHECK(p.state.serialize() != text);  // one source less
    REQUIRE(p.pm.projectPchs.size() == 1);
    CHECK(p.pm.projectPchs[0].name == name);
    CHECK(p.rootsFor("s1.cpp").empty());
    CHECK(p.rootsFor("s2.cpp") == Names{"big.h"});

    // A source that no longer includes it leaves; one that now does joins.
    p.put("s2.cpp", "int z;\n");
    p.put("alone.cpp", "#include \"big.h\"\n");
    p.choose();
    CHECK(p.rootsFor("s2.cpp").empty());
    CHECK(p.rootsFor("alone.cpp") == Names{"big.h"});
}

TEST_CASE("chooseProjectPchs leaves small headers alone", "[project_pch]") {
    auto files = sources(12, "#include \"small.h\"\n");
    files["small.h"] = bigHeader("f", 2'000);
    Project p("pch_small", files);
    p.choose();
    CHECK(p.pm.projectPchs.empty());
}

TEST_CASE("chooseProjectPchs keeps macros visible where they were", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\nint x;\n");
    files["big.h"] = bigHeader("f") + "#ifdef TWEAK\nint tweak;\n#endif\n";
    files["config.h"] = "#pragma once\n#define TWEAK\n";
    files["early.cpp"] = "#include \"config.h\"\n#include \"big.h\"\n";
    files["direct.cpp"] = "#define TWEAK 1\n#include \"big.h\"\n";
    files["late.cpp"] = "#include \"big.h\"\n#include \"config.h\"\n";
    files["other.cpp"] = "#define UNRELATED 1\n#include \"big.h\"\n";
    files["braces.cpp"] = "namespace n {\n#include \"big.h\"\n}\n";
    files["packed.cpp"] = "#pragma pack(1)\n#include \"big.h\"\n";
    Project p("pch_macros", files);
    p.choose();
    CHECK(p.rootsFor("s0.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("late.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("other.cpp") == Names{"big.h"});
    for (const char* f : {"early.cpp", "direct.cpp", "braces.cpp", "packed.cpp"}) {
        INFO(f);
        CHECK(p.rootsFor(f).empty());
    }
}

TEST_CASE("chooseProjectPchs: targets with other defines share what does not depend on them", "[project_pch]") {
    auto files = sources(6, "#include \"big.h\"\n");
    files["big.h"] = "#pragma once\n#include <lib.h>\n#ifdef _WIN32\n#include <nowhere.h>\n#ifdef EXPORTING\n#endif\n#endif\n#ifdef OWN\n#endif\n" + bigHeader("f");
    files["sys/lib.h"] = "#include <more.h>\n#ifdef EXPORTING_LIB\n#endif\n";
    files["sys/more.h"] = "int more;\n#ifndef MORE_SIZE\n#define MORE_SIZE 1\n#endif\n";
    const auto shared = [&](const std::string& define, const std::map<std::string, std::string>& more = {}) {
        auto all = files;
        for (const auto& [f, text] : more) all[f] = text;
        Project p("pch_defines", all);
        Target other = p.pm.targets[0];
        other.name = "u";
        other.compile.defines = {define};
        for (auto& s : other.sources) s.path = p.path("u" + s.path.substr(p.path("").size()));
        for (const auto& s : other.sources) p.put(s.path.substr(p.path("").size()), "#include \"big.h\"\n");
        p.pm.targets.push_back(std::move(other));
        p.choose();
        const auto users = [&](std::size_t t) {
            return std::ranges::count_if(p.pm.targets[t].sources, [](const SourceFile& s) { return s.projectPch == std::size_t{0}; });
        };
        return p.pm.projectPchs.size() == 1 && p.pm.projectPchs[0].compile.defines.empty() && users(0) == 6 && users(1) == 6;
    };
    CHECK(shared("EXPORTING"));  // only read on Windows
    CHECK(shared("UNRELATED=2"));
    CHECK_FALSE(shared("OWN"));
    CHECK_FALSE(shared("EXPORTING_LIB"));  // a system header reads it
    CHECK_FALSE(shared("MORE_SIZE=2"));    // and one that this one includes
    CHECK_FALSE(shared("private=public"));
    // An #include of a macro there: it could read anything.
    CHECK_FALSE(shared("UNRELATED=2", {{"sys/more.h", "#include MORE_FILE\n"}}));
}

TEST_CASE("chooseProjectPchs: macros defined side by side", "[project_pch]") {
    // One of them stands for all in the comparison, but not for one behind an include.
    auto files = sources(12, "#include \"big.h\"\nint x;\n");
    files["big.h"] = bigHeader("f") + "#ifdef THIRD\nint third;\n#endif\n#ifdef BEHIND\nint behind;\n#endif\n";
    files["config.h"] = "#pragma once\n#define FIRST\n#define SECOND\n#define THIRD\n";
    files["small.h"] = "#pragma once\n#ifdef FIRST\nint first;\n#endif\n";
    files["split.h"] = "#pragma once\n#define BEFORE\n#include \"big.h\"\n#define BEHIND\n";
    files["third.cpp"] = "#include \"config.h\"\n#include \"big.h\"\n";
    files["first.cpp"] = "#include \"config.h\"\n#include \"small.h\"\n";
    files["behind.cpp"] = "#include \"split.h\"\n";
    files["ahead.cpp"] = "#define BEHIND\n#include \"big.h\"\n";
    Project p("pch_alike", files);
    p.choose();
    CHECK(p.rootsFor("s0.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("behind.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("third.cpp").empty());
    CHECK(p.rootsFor("ahead.cpp").empty());
}

TEST_CASE("chooseProjectPchs: a header of the PCH defines what another header reads", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\n");
    files["big.h"] = bigHeader("f") + "#define FROM_BIG 1\n";
    files["reads.h"] = "#pragma once\n#ifdef FROM_BIG\nint a;\n#endif\n";
    files["before.cpp"] = "#include \"reads.h\"\n#include \"big.h\"\n";
    files["after.cpp"] = "#include \"big.h\"\n#include \"reads.h\"\n";
    Project p("pch_order", files);
    p.choose();
    CHECK(p.rootsFor("before.cpp").empty());
    CHECK(p.rootsFor("after.cpp") == Names{"big.h"});
}

TEST_CASE("chooseProjectPchs: no header moves past one that a build step writes", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\n");
    files["big.h"] = bigHeader("f");
    files["early.cpp"] = "#include \"gen.h\"\n#include \"big.h\"\n";
    files["late.cpp"] = "#include \"big.h\"\n#include \"gen.h\"\n";
    Project p("pch_generated", files);
    p.pm.targets[0].genHeaderDeps = {p.path("gen.h")};  // not there yet
    p.choose();
    CHECK(p.rootsFor("s0.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("late.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("early.cpp").empty());
    // Made meanwhile: the same choice.
    p.put("gen.h", "#pragma once\nint g;\n");
    p.choose();
    CHECK(p.rootsFor("late.cpp") == Names{"big.h"});
    CHECK(p.rootsFor("early.cpp").empty());
}

TEST_CASE("chooseProjectPchs: headers that include <windows.h>", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\nint x;\n");
    files["sdk/windows.h"] = "#pragma once\n#include \"winbase.h\"\n#ifndef NOLOGO\n#define LOGO 1\n#endif\n";
    files["sdk/winbase.h"] = "#pragma once\n#include <vcruntime.h>\n#define DeleteFile DeleteFileA\n#define SMALL char\n";
    files["sdk/vcruntime.h"] = "#pragma once\n#ifdef __gone\n#include <gone.h>\n#endif\n";
    files["big.h"] = "#pragma once\n#include \"port.h\"\n" + bigHeader("f");
    files["port.h"] = "#pragma once\n#ifdef OS_POSIX\n#include <sys/mman.h>\n#define SMALL 1\n#elif defined(OS_WIN)\n#include <windows.h>\n#undef DeleteFile\n#endif\n";
    // Uses the name of a macro that is gone again after port.h; undefines it first, or not.
    files["file.h"] = "#pragma once\n#include \"port.h\"\n#ifdef DeleteFile\n#undef DeleteFile\n#endif\nvoid DeleteFile();\n";
    files["early.h"] = "#pragma once\nvoid DeleteFile();\n";
    files["small.h"] = "#pragma once\nint SMALL = 0;\n";
    files["s0.cpp"] = "#include \"early.h\"\n#include \"file.h\"\n#include \"big.h\"\n";
    files["s1.cpp"] = "#include \"small.h\"\n#include \"big.h\"\n";       // SMALL would be a macro
    files["s2.cpp"] = "#define NOLOGO\n#include \"big.h\"\n";              // <windows.h> reads it
    files["s3.cpp"] = "#include <windows.h>\n#include \"big.h\"\n";        // the same order as without
    files["s4.cpp"] = "#include \"big.h\"\n#include \"small.h\"\n";
    Project p("pch_windows", files, true);
    p.pm.targets[0].compile.defines = {"OS_WIN"};
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 1);
    for (const auto f : {"s0.cpp", "s3.cpp", "s4.cpp", "s5.cpp"}) CHECK(p.rootsFor(f) == Names{"big.h"});
    CHECK(p.rootsFor("s1.cpp").empty());
    CHECK(p.rootsFor("s2.cpp").empty());
    // The plan after an edit comes to the same.
    const auto before = p.state;
    p.choose();
    CHECK(p.state == before);
    CHECK(std::ranges::none_of(p.state.files, [](const auto& f) { return f.first.starts_with('<'); }));

    // A header that a build step writes may define anything.
    p.put("port.h", files["port.h"] + "#include \"generated.h\"\n");
    p.put("s5.cpp", "#include \"early.h\"\n#include \"big.h\"\n");
    p.pm.targets[0].genHeaderDeps = {p.path("generated.h")};
    p.choose();
    CHECK(p.rootsFor("s5.cpp").empty());
}

TEST_CASE("chooseProjectPchs: what was read in system headers is kept", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\nint x;\n");
    files["sdk/windows.h"] = "#pragma once\n#include <winbase.h>\n#ifdef EXTRA\n#define MORE char\n#endif\n";
    files["sdk/winbase.h"] = "#pragma once\n#define SMALL char\n#ifdef int\n#define int EMIT WARNING\n#error int is a macro\n#endif\n";
    files["big.h"] = "#pragma once\n#include <windows.h>\n" + bigHeader("f");
    files["s1.cpp"] = "int SMALL;\n#include \"small.h\"\n#include \"big.h\"\n";
    files["small.h"] = "#pragma once\nint SMALL = 0;\n";
    files["s2.cpp"] = "#include \"more.h\"\n#include \"big.h\"\n";
    files["more.h"] = "#pragma once\nint MORE = 0;\n";
    Project p("pch_scans", files, true);
    p.scans = p.root / "scans";
    const auto check = [&](const Names& s1, const Names& s2) {
        for (int i = 0; i < 2; ++i) {  // read, then kept
            p.state = {};
            p.choose();
            CHECK(p.rootsFor("s0.cpp") == Names{"big.h"});
            CHECK(p.rootsFor("s1.cpp") == s1);
            CHECK(p.rootsFor("s2.cpp") == s2);
        }
    };
    check({}, {"big.h"});
    // Another project asks the same headers about other macros.
    p.pm.targets[0].compile.defines = {"EXTRA"};
    check({}, {});
    p.put("sdk/winbase.h", "#pragma once\n");
    check({"big.h"}, {});
    // Damaged: read again.
    REQUIRE(std::ranges::distance(fs::directory_iterator(p.scans)) == 1);
    const auto file = fs::directory_iterator(p.scans)->path();
    fs::resize_file(file, fs::file_size(file) / 2);
    p.pm.targets[0].compile.defines = {};
    check({"big.h"}, {"big.h"});
}

TEST_CASE("chooseProjectPchs precompiles a system header that is worth it", "[project_pch]") {
    auto files = sources(12, "#include <windows.h>\nint x;\n");
    files["sdk/windows.h"] = bigHeader("w", 8'000'000);
    files["s0.cpp"] = "#define WIN32_LEAN_AND_MEAN\n#include <windows.h>\n";
    Project p("pch_windows_h", files, true);
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 1);
    CHECK(p.pm.projectPchs[0].roots == Names{"<windows.h>"});
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 1);
}

TEST_CASE("chooseProjectPchs: an #include of a macro on Windows", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\n#include HEADER\n");
    files["sdk/windows.h"] = "#pragma once\n";
    files["big.h"] = bigHeader("f");
    files["s0.cpp"] = "#include HEADER\n#include \"big.h\"\n";  // may define anything
    Project p("pch_windows_computed", files, true);
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 1);
    CHECK(p.rootsFor("s0.cpp").empty());
    CHECK(p.rootsFor("s1.cpp") == Names{"big.h"});
    // Not where nothing defines the macro.
    files["s0.cpp"] = "#ifdef HEADER\n#include HEADER\n#endif\n#include \"big.h\"\n";
    for (int i = 1; i < 12; ++i) files["s" + std::to_string(i) + ".cpp"] = files["s0.cpp"];
    Project q("pch_windows_computed", files, true);
    q.choose();
    CHECK(q.rootsFor("s0.cpp") == Names{"big.h"});
    q.put("s1.cpp", "#define HEADER <windows.h>\n#include \"big.h\"\n");
    q.choose();
    CHECK(q.rootsFor("s0.cpp").empty());
}

TEST_CASE("chooseProjectPchs: macros that every target defines turn off those of <windows.h>", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\n");
    files["sdk/windows.h"] = "#pragma once\n#ifndef NOMINMAX\n#define min(a, b) 0\n#endif\n";
    files["big.h"] = "#pragma once\n#include <windows.h>\n" + bigHeader("f");
    files["min.h"] = "#pragma once\nint min(int, int);\n";
    files["s0.cpp"] = "#include \"min.h\"\n#include \"big.h\"\n";
    for (const bool all : {false, true}) {
        Project p("pch_windows_nominmax", files, true);
        if (all) p.pm.targets[0].compile.defines = {"NOMINMAX"};
        p.choose();
        CHECK(p.rootsFor("s0.cpp") == (all ? Names{"big.h"} : Names{}));
        CHECK(p.rootsFor("s1.cpp") == Names{"big.h"});
        if (!all) continue;
        // Not when a file undefines it.
        p.put("s1.cpp", "#undef NOMINMAX\n#include \"big.h\"\n");
        p.choose();
        CHECK(p.rootsFor("s0.cpp").empty());
    }
}

TEST_CASE("chooseProjectPchs: <winnt.h> has a memcpy of its own only on demand", "[project_pch]") {
    auto files = sources(12, "#include \"big.h\"\n");
    files["sdk/windows.h"] = "#pragma once\n#ifdef _DBG_MEMCPY_INLINE_\n#define memcpy memcpy_inline\n#endif\n";
    files["big.h"] = "#pragma once\n#include <windows.h>\n" + bigHeader("f");
    files["copy.h"] = "#pragma once\ninline void copy(void* a, void* b) { memcpy(a, b, 1); }\n";
    files["s0.cpp"] = "#include \"copy.h\"\n#include \"big.h\"\n";
    for (const bool set : {false, true}) {
        Project p("pch_windows_memcpy", files, true);
        if (set) p.pm.targets[0].compile.defines = {"_DBG_MEMCPY_INLINE_"};
        p.choose();
        CHECK(p.rootsFor("s0.cpp") == (set ? Names{} : Names{"big.h"}));
        CHECK(p.rootsFor("s1.cpp") == Names{"big.h"});
    }
}

TEST_CASE("chooseProjectPchs: with Clang, one adds to another", "[project_pch]") {
    auto files = sources(8, "#include \"low.h\"\n#include \"high.h\"\n");
    for (int i = 0; i < 8; ++i) files["low" + std::to_string(i) + ".cpp"] = "#include \"low.h\"\n";
    files["low.h"] = bigHeader("f", 50'000);
    files["high.h"] = bigHeader("g", 50'000);
    Project gcc("pch_chain_gcc", files);
    gcc.choose();
    CHECK(gcc.pm.projectPchs.empty());  // each would hold the standard headers again

    Project p("pch_chain", files, false, true);
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 2);
    CHECK_FALSE(p.pm.projectPchs[0].base);
    CHECK(p.pm.projectPchs[1].base == 0u);
    CHECK(p.rootsFor("low0.cpp") == Names{"low.h"});
    CHECK(p.rootsFor("s0.cpp") == Names{"low.h", "high.h"});

    // The lower one stays while another adds to it, also without sources of its own.
    const auto state = p.state;
    CHECK(ProjectPchState::parse(state.serialize()) == state);
    const auto names = std::pair(p.pm.projectPchs[0].name, p.pm.projectPchs[1].name);
    for (int i = 0; i < 8; ++i) p.put("low" + std::to_string(i) + ".cpp", "int x;\n");
    p.choose();
    REQUIRE(p.pm.projectPchs.size() == 2);
    CHECK(std::pair(p.pm.projectPchs[0].name, p.pm.projectPchs[1].name) == names);
    CHECK(p.pm.projectPchs[1].base == 0u);
}
