// Golden argv tests for the option mapping (Doc 16 §16.5) and the
// discovery parsers. No installed compiler is needed.
#include "catch_amalgamated.hpp"

#include <kestrel/toolchain/toolchain.hpp>

#include "../../../src/toolchain/detail/cache.hpp"

#include <algorithm>
#include <fstream>

using namespace kestrel;
using namespace kestrel::toolchain;

namespace {

std::unique_ptr<Toolchain> msvc() {
    MsvcInstall mi;
    mi.clPath = "C:\\VS\\cl.exe";
    mi.linkPath = "C:\\VS\\link.exe";
    mi.libPath = "C:\\VS\\lib.exe";
    mi.version = "19.44.35207";
    return makeMsvc(mi);
}

std::unique_ptr<Toolchain> clangCl(bool lld) {
    ClangClInstall ci;
    ci.msvc.clPath = "C:\\VS\\cl.exe";
    ci.msvc.linkPath = "C:\\VS\\link.exe";
    ci.msvc.libPath = "C:\\VS\\lib.exe";
    ci.msvc.vcToolsVersion = "14.44.35207";
    ci.clangClPath = "C:\\LLVM\\clang-cl.exe";
    ci.linkerPath = lld ? "C:\\LLVM\\lld-link.exe" : "C:\\VS\\link.exe";
    ci.archiverPath = "C:\\LLVM\\llvm-lib.exe";
    ci.lldLink = lld;
    ci.version = "19.1.5";
    return makeClangCl(ci);
}

std::unique_ptr<Toolchain> gcc(std::string linker = "") {
    GccInstall gi;
    gi.linker = std::move(linker);
    gi.cc = "/usr/bin/gcc";
    gi.cxx = "/usr/bin/g++";
    gi.ar = "/usr/bin/ar";
    gi.version = "14.2.0";
    gi.targetTriple = "x86_64-linux-gnu";
    return makeGcc(gi);
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
    return s;
}

CompileOptions debugOpts() {
    CompileOptions o;
    o.defines = {"A", "B=2"};
    o.includes = {{"C:/p/inc", false}, {"C:/vcpkg/include", true}};
    return o;
}

}  // namespace

TEST_CASE("MSVC compile argv: debug defaults") {
    auto tc = msvc();
    auto inv = tc->compile(debugOpts(), {"C:/p/a.cpp", "C:/p/out/a.obj", ""});
    CHECK(inv.depsStyle == DepsStyle::MsvcShowIncludes);
    CHECK(join(inv.argv) ==
          "C:\\VS\\cl.exe /nologo /showIncludes /FC /diagnostics:caret /TP /std:c++20 /EHsc /permissive- "
          "/Zc:__cplusplus /Zc:preprocessor /utf-8 /W3 /Od /RTC1 /Z7 /MDd /DA /DB=2 /IC:/p/inc "
          "/external:IC:/vcpkg/include /external:W0 /c C:/p/a.cpp /FoC:/p/out/a.obj");
}

TEST_CASE("MSVC compile argv: release, strict determinism, C source") {
    auto tc = msvc();
    CompileOptions o;
    o.language = Language::C;
    o.cStd = CStd::C17;
    o.optimize = Optimize::Speed;
    o.runtime = Runtime::Dynamic;
    o.deterministic = true;
    o.warnings = Warnings::High;
    o.warningsAsErrors = true;
    auto inv = tc->compile(o, {"a.c", "a.obj", ""});
    CHECK(join(inv.argv) ==
          "C:\\VS\\cl.exe /nologo /showIncludes /FC /diagnostics:caret /TC /std:c17 /Zc:preprocessor /utf-8 "
          "/W4 /WX /O2 /Ob2 /Gy /Gw /Z7 /MD /DNDEBUG /Brepro /c a.c /Foa.obj");
}

TEST_CASE("MSVC: a warning level in compile_options replaces the default one (no D9025)") {
    auto tc = msvc();
    CompileOptions o;
    o.warnings = Warnings::High;
    o.extraFlags = {"/w"};
    const std::string argv = join(tc->compile(o, {"a.c", "a.obj", ""}).argv);
    CHECK(argv.find("/W4") == std::string::npos);
    CHECK(argv.find(" /w ") != std::string::npos);
    o.extraFlags = {"/wd4996"};  // not a level: the default stays
    CHECK(join(tc->compile(o, {"a.c", "a.obj", ""}).argv).find("/W4") != std::string::npos);
}

TEST_CASE("MSVC option permutations map one-to-one") {
    auto tc = msvc();
    auto has = [&](const CompileOptions& o, std::string_view flag) {
        auto inv = tc->compile(o, {"a.cpp", "a.obj", ""});
        return std::ranges::find(inv.argv, flag) != inv.argv.end();
    };
    CompileOptions o;
    o.cxxStd = CxxStd::Cxx17;
    CHECK(has(o, "/std:c++17"));
    o.cxxStd = CxxStd::Cxx23;
    CHECK(has(o, "/std:c++latest"));
    o.runtime = Runtime::Static;
    CHECK(has(o, "/MT"));
    o.runtime = Runtime::StaticDebug;
    CHECK(has(o, "/MTd"));
    o.optimize = Optimize::Size;
    CHECK(has(o, "/O1"));
    o.optimize = Optimize::Max;
    CHECK(has(o, "/Ob3"));
    o.debugInfo = DebugInfo::None;
    CHECK_FALSE(has(o, "/Z7"));
    o.rtti = false;
    CHECK(has(o, "/GR-"));
    o.exceptions = false;
    CHECK_FALSE(has(o, "/EHsc"));
    o.warnings = Warnings::Off;
    CHECK(has(o, "/W0"));
    o.warnings = Warnings::Max;
    CHECK(has(o, "/Wall"));
    o.conformance = false;
    CHECK_FALSE(has(o, "/permissive-"));
    o.utf8 = false;
    CHECK_FALSE(has(o, "/utf-8"));
    o.extraFlags = {"/bigobj"};
    auto inv = tc->compile(o, {"a.cpp", "a.obj", ""});
    // Raw flags come after everything we generate, before the source.
    CHECK(inv.argv[inv.argv.size() - 4] == "/bigobj");
}

TEST_CASE("MSVC link: debug DLL with import library") {
    auto tc = msvc();
    LinkOptions o;
    o.kind = BinaryKind::SharedLibrary;
    LinkRequest r;
    r.objects = {"o/a.obj"};
    r.libraries = {"lib/m.lib"};
    r.output = "bin/r.dll";
    r.importLib = "lib/r.lib";
    r.pdb = "bin/r.pdb";
    auto inv = tc->link(o, r, "rsp/x.rsp");
    CHECK(join(inv.argv) == "C:\\VS\\link.exe /nologo @rsp/x.rsp");
    CHECK(inv.rspContent.starts_with(
        "/OUT:bin/r.dll\r\n/MACHINE:X64\r\n/DLL\r\n/IMPLIB:lib/r.lib\r\n/DEBUG:FULL\r\n/PDB:bin/r.pdb\r\n"
        "/INCREMENTAL\r\n/OPT:NOREF\r\n/OPT:NOICF\r\no/a.obj\r\nlib/m.lib\r\nkernel32.lib\r\n"));
    CHECK(inv.implicitOutputs == std::vector<std::string>{"lib/r.exp", "bin/r.pdb", "bin/r.ilk"});
    // Strict determinism: an incremental link depends on the previous one.
    o.deterministic = true;
    const auto strict = tc->link(o, r, "rsp/x.rsp");
    CHECK(strict.rspContent.find("/INCREMENTAL:NO\r\n/OPT:NOREF\r\n/OPT:NOICF\r\n") != std::string::npos);
    CHECK(strict.implicitOutputs == std::vector<std::string>{"lib/r.exp", "bin/r.pdb"});
    CHECK(strict.removeOutputFirst);  // link.exe would update the old PDB
    CHECK_FALSE(inv.removeOutputFirst);
}

TEST_CASE("MSVC link: release exe, windows subsystem, deterministic") {
    auto tc = msvc();
    LinkOptions o;
    o.optimize = Optimize::Speed;
    o.subsystem = Subsystem::Windows;
    o.deterministic = true;
    o.defaultSystemLibs = false;
    LinkRequest r;
    r.objects = {"a b.obj"};
    r.output = "bin/app.exe";
    auto inv = tc->link(o, r, "x.rsp");
    CHECK(inv.rspContent ==
          "/OUT:bin/app.exe\r\n/MACHINE:X64\r\n/SUBSYSTEM:WINDOWS\r\n/DEBUG:FULL\r\n/INCREMENTAL:NO\r\n"
          "/OPT:REF\r\n/OPT:ICF\r\n/Brepro\r\n/PDBALTPATH:%_PDB%\r\n\"a b.obj\"\r\n");
}

TEST_CASE("MSVC archive") {
    auto inv = msvc()->archive({{"a.obj", "b.obj"}, "lib/x.lib"}, "r.rsp");
    CHECK(join(inv.argv) == "C:\\VS\\lib.exe /nologo @r.rsp");
    CHECK(join(msvc()->archive({{"a.obj"}, "lib/x.lib", true}, "r.rsp").argv) == "C:\\VS\\lib.exe /nologo /Brepro @r.rsp");
    CHECK(inv.rspContent == "/OUT:lib/x.lib\r\na.obj\r\nb.obj\r\n");
    CHECK_FALSE(inv.removeOutputFirst);
}

TEST_CASE("clang-cl: MSVC options with LLVM tools") {
    auto tc = clangCl(true);
    CHECK(tc->family() == Family::ClangCl);
    CHECK(tc->showIncludesPrefix() == "Note: including file:");
    auto inv = tc->compile(debugOpts(), {"C:/p/a.cpp", "C:/p/out/a.obj", ""});
    CHECK(inv.depsStyle == DepsStyle::MsvcShowIncludes);
    CHECK(join(inv.argv) ==
          "C:\\LLVM\\clang-cl.exe /nologo /showIncludes /FC /diagnostics:caret /TP /std:c++20 /EHsc /permissive- "
          "/Zc:__cplusplus /utf-8 /W3 /Od /Z7 -Xclang -gsrc-hash=sha256 -gcodeview-ghash /MDd /DA /DB=2 /IC:/p/inc "
          "/external:IC:/vcpkg/include /external:W0 /c C:/p/a.cpp /FoC:/p/out/a.obj");
    CompileOptions o = debugOpts();
    o.optimize = Optimize::Max;
    o.warnings = Warnings::Max;
    const std::string rel = join(tc->compile(o, {"a.cpp", "a.obj", ""}).argv);
    CHECK(rel.find("/Ob2") != std::string::npos);
    CHECK(rel.find("/Ob3") == std::string::npos);
    CHECK(rel.find("/W4 -Wextra") != std::string::npos);
    CHECK(rel.find("/Wall") == std::string::npos);

    // One that adds to another: /Yc would lose which of its headers have #pragma once.
    CompileOptions chained = debugOpts();
    chained.pch = PchOptions{PchOptions::Mode::Create, "p.hxx", "p.pch", false, "std.pch"};
    const std::string made = join(tc->compile(chained, {"p.hxx", "p.pch", ""}).argv);
    CHECK(made.contains("-Xclang -include-pch -Xclang std.pch -Xclang -emit-pch"));
    CHECK_FALSE(made.contains("/Y"));
    chained.pch->mode = PchOptions::Mode::Use;
    CHECK(join(tc->compile(chained, {"a.cpp", "a.obj", ""}).argv).contains("-Xclang -include-pch -Xclang p.pch /c"));
    // Templates that are parsed late crash Clang there.
    chained.conformance = false;
    chained.cxxStd = CxxStd::Cxx17;
    CHECK_FALSE(tc->pchExtends(chained));
    chained.cxxStd = CxxStd::Cxx20;
    CHECK(tc->pchExtends(chained));
    CHECK_FALSE(msvc()->pchExtends(chained));

    // Portable cache keys: names relative to the root, and no symbol named after the header's object.
    CompileOptions portable = debugOpts();
    portable.pathMapRoot = "C:/p";
    portable.pch = PchOptions{PchOptions::Mode::Create, "h.hxx", "h.pch", false};
    CHECK(join(msvc()->compile(portable, {"a.cpp", "a.obj", ""}).argv).contains("/d1trimfile:C:/p/ "));
    CHECK(join(msvc()->compile(portable, {"a.cpp", "a.obj", ""}).argv).contains("/Yl- "));
    portable.pch->mode = PchOptions::Mode::Use;
    CHECK_FALSE(join(msvc()->compile(portable, {"a.cpp", "a.obj", ""}).argv).contains("/Yl-"));

    // A shared std PCH: without optimization its inline functions are compiled once, and a user's own
    // defines give no warning. cl knows none of the flags.
    for (const bool create : {true, false}) {
        CompileOptions p = debugOpts();
        p.pch = PchOptions{create ? PchOptions::Mode::Create : PchOptions::Mode::Use, "h.hxx", "h.pch", create};
        const std::string c = join(tc->compile(p, {"a.cpp", "a.obj", ""}).argv);
        CHECK(c.contains("/clang:-fpch-codegen") == create);
        CHECK(c.contains("-Xclang -fno-pch-timestamp") == create);
        CHECK(c.contains("-Wno-clang-cl-pch") == !create);
        CHECK_FALSE(join(msvc()->compile(p, {"a.cpp", "a.obj", ""}).argv).contains("clang"));
        p.optimize = Optimize::Speed;
        CHECK_FALSE(join(tc->compile(p, {"a.cpp", "a.obj", ""}).argv).contains("-fpch-codegen"));
    }

    // lld-link: no incremental linking and no .ilk in Debug.
    LinkOptions lo;
    lo.kind = BinaryKind::Executable;
    auto link = tc->link(lo, {{"a.obj"}, {}, "C:/p/out/app.exe", "", "C:/p/out/app.pdb", ""}, "app.rsp");
    CHECK(link.argv.front() == "C:\\LLVM\\lld-link.exe");
    CHECK(link.rspContent.find("/INCREMENTAL:NO\r\n/OPT:NOREF\r\n/OPT:NOICF") != std::string::npos);
    CHECK(std::ranges::none_of(link.implicitOutputs, [](const std::string& x) { return x.ends_with(".ilk"); }));
    CHECK(tc->archive({{"a.obj"}, "C:/p/out/a.lib"}, "a.rsp").argv.front() == "C:\\LLVM\\llvm-lib.exe");
    // vcpkg ports keep building with cl.exe (same ABI).
    CHECK(tc->packageBuildInfo().cxx == "C:\\VS\\cl.exe");
    CHECK(tc->packageBuildInfo().msvcToolsetVersion == "14.44");

    // Without lld-link, link.exe links incrementally as for MSVC.
    auto linkExe = clangCl(false)->link(lo, {{"a.obj"}, {}, "C:/p/out/app.exe", "", "C:/p/out/app.pdb", ""}, "app.rsp");
    CHECK(linkExe.argv.front() == "C:\\VS\\link.exe");
    CHECK(linkExe.rspContent.find("/INCREMENTAL\r\n") != std::string::npos);
}

TEST_CASE("GCC compile, link and archive") {
    auto tc = gcc();
    CompileOptions o = debugOpts();
    o.positionIndependent = true;
    auto inv = tc->compile(o, {"/p/a.cpp", "/p/a.o", "/p/a.o.d"});
    CHECK(inv.depsStyle == DepsStyle::GccDepfile);
    CHECK(join(inv.argv) ==
          "/usr/bin/g++ -std=c++20 -O0 -g -pipe -fPIC -DA -DB=2 -IC:/p/inc -isystem C:/vcpkg/include -MD -MF /p/a.o.d "
          "-c /p/a.cpp -o /p/a.o");

    LinkOptions lo;
    lo.kind = BinaryKind::SharedLibrary;
    LinkRequest r;
    r.objects = {"a.o"};
    r.libraries = {"lib/libm.a", "pthread"};
    r.output = "bin/libr.so";
    r.soname = "libr.so";
    auto l = tc->link(lo, r, "x.rsp");
    CHECK(join(l.argv) == "/usr/bin/g++ @x.rsp");
    CHECK(l.rspContent == "-shared\n-Wl,-soname,libr.so\n-Wl,-rpath,$ORIGIN\n-g\n-o\nbin/libr.so\na.o\nlib/libm.a\n-lpthread\n");

    auto ar = tc->archive({{"a.o"}, "lib/libx.a"}, "y.rsp");
    CHECK(join(ar.argv) == "/usr/bin/ar qcsDT lib/libx.a @y.rsp");
    CHECK(ar.removeOutputFirst);

    // Precompiled headers instantiate their templates, where the plugin for it works.
    CHECK(tc->naming().pchEnd.empty());
    GccInstall withPlugin;
    withPlugin.cxx = "/usr/bin/g++";
    withPlugin.pchPlugin = ".kestrel/toolchains/p.so";
    const auto plugin = makeGcc(withPlugin);
    CHECK(plugin->naming().pchEnd.find("#pragma kestrel instantiate\n") != std::string::npos);
    o.pch = PchOptions{PchOptions::Mode::Create, "h.hxx", "h.hxx.gch"};
    CHECK(join(plugin->compile(o, {"h.hxx", "h.hxx.gch", "h.d"}).argv).find(" -fplugin=.kestrel/toolchains/p.so ") != std::string::npos);
    o.pch->mode = PchOptions::Mode::Use;
    CHECK(join(plugin->compile(o, {"a.cpp", "a.o", "a.d"}).argv).find("-fplugin") == std::string::npos);
    // GCC wants the defines that a precompiled header was not made with after it.
    CHECK(plugin->naming().pchDefinesAfter);
    o.pch->defines = "d.hxx";
    CHECK(join(plugin->compile(o, {"a.cpp", "a.o", "a.d"}).argv).find(" -include h.hxx -include d.hxx ") != std::string::npos);

    // A discovered fast linker (Doc 19 P1) goes first in the link arguments.
    CHECK(gcc("mold")->link(lo, r, "x.rsp").rspContent.starts_with("-shared\n-Wl,-soname,libr.so\n-fuse-ld=mold\n"));
    r.oneOfMany = true;  // linked together with many others
    CHECK(gcc("lld")->link(lo, r, "x.rsp").rspContent.contains("-Wl,--threads=1\n"));
    CHECK_FALSE(gcc("")->link(lo, r, "x.rsp").rspContent.contains("--threads"));  // GNU ld has none
}

TEST_CASE("platforms: names and target triples") {
    const std::vector<std::string> custom{"board", "android-arm64"};
    CHECK(platformName("ios", {}).value() == "ios-arm64");
    CHECK(platformName("ios-simulator-x86_64", {}).value() == "ios-simulator-x86_64");
    CHECK(platformName("android-aarch64", {}).value() == "android-arm64");
    CHECK(platformName("emscripten", {}).value() == "emscripten");
    CHECK(platformName("board", custom).value() == "board");
    CHECK(platformName("arm-none-eabi", {}).value() == "arm-none-eabi");
    CHECK(platformName("native", {}).value().empty());
    const auto unknown = platformName("androd-arm64", {});
    REQUIRE_FALSE(unknown);
    CHECK(unknown.error().code == "E3010");
    CHECK(unknown.error().help.front() == "did you mean 'android'?");
    CHECK_FALSE(platformName("../evil-x", {}));  // it becomes a folder

    struct Case {
        const char *triple, *os, *arch;
        ObjectFormat format;
        bool simulator = false;
    };
    for (const auto& c : {Case{"aarch64-linux-android24", "android", "aarch64", ObjectFormat::Elf},
                          Case{"x86_64-linux-gnu", "linux", "x86_64", ObjectFormat::Elf},
                          Case{"i686-w64-mingw32", "windows", "x86", ObjectFormat::Coff},
                          Case{"arm64-apple-darwin24.6.0", "macos", "aarch64", ObjectFormat::MachO},
                          Case{"arm64-apple-ios16.3-simulator", "ios", "aarch64", ObjectFormat::MachO, true},
                          Case{"wasm32-unknown-emscripten", "emscripten", "wasm32", ObjectFormat::Wasm},
                          Case{"wasm32-wasip1", "wasi", "wasm32", ObjectFormat::Wasm},
                          Case{"arm-none-eabi", "none", "arm", ObjectFormat::Elf}}) {
        INFO(c.triple);
        const Platform p = platformOfTriple(c.triple);
        CHECK(p.os == c.os);
        CHECK(p.arch == c.arch);
        CHECK(p.format == c.format);
        CHECK(p.simulator == c.simulator);
    }
    CHECK_FALSE(platformOfTriple("wasm32-wasip1").sharedLibraries());
    const auto named = [](std::string_view name, std::string_view target = {}) {
        const Platform p = platformNamed(name, target);
        return p.os + "/" + p.arch;
    };
    CHECK(named("") == std::string(hostOs()) + "/" + std::string(hostArch()));
    CHECK(named("android-arm64") == "android/aarch64");
    CHECK(named("emscripten") == "emscripten/wasm32");
    CHECK(named("riscv64-linux-gnu") == "linux/riscv64");
    CHECK(named("board", "arm-none-eabi") == "none/arm");
}

TEST_CASE("GCC and Clang link for each object format") {
    const auto tool = [](const char* triple, std::vector<std::string> flags = {}) {
        GccInstall gi;
        gi.family = Family::Clang;
        gi.cc = "cc", gi.cxx = "c++", gi.ar = "ar";
        gi.version = "18.1.0";
        gi.targetTriple = triple;
        gi.flags = std::move(flags);
        return makeGcc(gi);
    };
    CompileOptions o;
    o.positionIndependent = true;
    LinkOptions shared;
    shared.kind = BinaryKind::SharedLibrary;
    LinkRequest r;
    r.objects = {"a.o"};
    r.soname = "libr";
    r.libraries = {"Foundation.framework", "z"};
    const auto has = [](const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; };

    const auto mac = tool("arm64-apple-macosx13.3", {"-isysroot", "/sdk"});
    CHECK(mac->naming().sharedSuffix == ".dylib");
    CHECK(has(join(mac->compile(o, {"a.mm", "a.o", "a.d"}).argv), "c++ -isysroot /sdk "));
    r.output = "bin/libr.dylib";
    const auto dylib = mac->link(shared, r, "x.rsp");
    CHECK(has(dylib.rspContent, "-dynamiclib\n"));
    CHECK(has(dylib.rspContent, "-install_name\n@rpath/libr"));
    CHECK(has(dylib.rspContent, "-Wl,-reproducible\n"));
    CHECK(has(dylib.rspContent, "-framework\nFoundation\n"));
    CHECK(has(dylib.rspContent, "-lz\n"));
    CHECK_FALSE(has(dylib.rspContent, "$ORIGIN"));

    const auto mingw = tool("x86_64-w64-mingw32");
    CHECK(mingw->naming().executableSuffix == ".exe");
    CHECK_FALSE(has(join(mingw->compile(o, {"a.cpp", "a.o", "a.d"}).argv), "-fPIC"));
    r.output = "bin/r.dll";
    r.importLib = "lib/libr.dll.a";
    r.libraries.clear();
    CHECK(has(mingw->link(shared, r, "x.rsp").rspContent, "--out-implib\n-Xlinker\nlib/libr.dll.a"));

    r.importLib.clear();
    r.output = "bin/app.js";
    const auto js = tool("wasm32-unknown-emscripten")->link({}, r, "x.rsp");
    CHECK(has(js.rspContent, "-fwasm-exceptions\n"));
    CHECK(js.implicitOutputs == std::vector<std::string>{"bin/app.wasm"});
    CHECK(has(join(tool("wasm32-wasip1")->compile(o, {"a.cpp", "a.o", "a.d"}).argv), "-fno-exceptions"));
}

TEST_CASE("response file encoding") {
    CHECK(encodeRsp("ab", RspEncoding::Utf8) == "ab");
    CHECK(encodeRsp("ab", RspEncoding::Utf16LeBom) == std::string("\xFF\xFE" "a\0b\0", 6));
    // U+00E6 (æ) and U+1F600 (surrogate pair)
    CHECK(encodeRsp("\xC3\xA6", RspEncoding::Utf16LeBom) == std::string("\xFF\xFE\xE6\x00", 4));
    CHECK(encodeRsp("\xF0\x9F\x98\x80", RspEncoding::Utf16LeBom) == std::string("\xFF\xFE\x3D\xD8\x00\xDE", 6));
    CHECK(detail::utf16leToUtf8(encodeRsp("x\xC3\xA6\xF0\x9F\x98\x80", RspEncoding::Utf16LeBom)) ==
          "x\xC3\xA6\xF0\x9F\x98\x80");
}

TEST_CASE("rsp quoting per family") {
    CHECK(rspQuote("a b", Family::Msvc) == "\"a b\"");
    CHECK(rspQuote("a b", Family::Gcc) == "\"a b\"");
    CHECK(rspQuote("a\\b c", Family::Gcc) == "\"a\\\\b c\"");
    CHECK(rspQuote("plain", Family::Gcc) == "plain");
}

TEST_CASE("discovery parsers") {
    auto env = detail::parseSetOutput("PATH=C:\\a;C:\\b\r\nINCLUDE=C:\\inc\r\n=C:=C:\\\r\nbogus\r\n");
    REQUIRE(env.size() == 2);
    CHECK(env[0] == std::pair<std::string, std::string>{"INCLUDE", "C:\\inc"});
    CHECK(env[1].first == "PATH");

    const std::string probe =
        "kestrel_probe.cpp\r\nNote: including file: C:\\Users\\x\\probe\\kestrel_probe.h\r\n";
    CHECK(detail::parseShowIncludesPrefix(probe, "kestrel_probe.h") == "Note: including file:");
    const std::string french = "Remarque : inclusion du fichier :  C:\\p\\kestrel_probe.h\n";
    CHECK(detail::parseShowIncludesPrefix(french, "kestrel_probe.h") == "Remarque : inclusion du fichier :");
    CHECK_FALSE(detail::parseShowIncludesPrefix("nothing", "kestrel_probe.h"));

    CHECK(detail::parseClVersion("Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for x64\n") ==
          "19.44.35207");
    CHECK(detail::parseClVersion("Compilateur d'optimisation Microsoft (R) C/C++ version 19.40.33811.2 pour x64") ==
          "19.40.33811.2");
    CHECK_FALSE(detail::parseClVersion("no version here 1.2"));
    CHECK(detail::parseClangVersion("clang version 19.1.5\nTarget: x86_64-pc-windows-msvc\n") == "19.1.5");
    CHECK(detail::parseClangVersion("Ubuntu clang version 18.1.3 (1ubuntu1)\n") == "18.1.3");
    CHECK_FALSE(detail::parseClangVersion("Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207"));
}

TEST_CASE("toolchain cache round trip and stamp validation") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(KESTREL_TEST_TMP) / "cache";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path tool = dir / "tool";
    { std::ofstream(tool) << "v1"; }
    detail::CacheRecord rec;
    rec.stamps.push_back(*detail::stamp(tool));
    rec.fields["cl"] = "C:\\with\ttab\\cl.exe";
    rec.env = {{"PATH", "a;b"}, {"MULTI", "line1\nline2"}};
    REQUIRE(detail::storeCache(dir / "c.txt", rec));
    auto back = detail::loadCache(dir / "c.txt");
    REQUIRE(back);
    CHECK(back->field("cl") == "C:\\with\ttab\\cl.exe");
    CHECK(back->env == rec.env);
    CHECK(detail::stampsValid(*back));
    { std::ofstream(tool) << "version 2, longer"; }
    CHECK_FALSE(detail::stampsValid(*back));
}

TEST_CASE("LTO: compile, archive and link flags per toolchain") {
    CompileOptions c;
    c.optimize = Optimize::Speed;
    c.lto = Lto::Thin;
    LinkOptions l;
    l.optimize = Optimize::Speed;
    l.debugInfo = DebugInfo::None;
    l.lto = Lto::Thin;
    LinkRequest r;
    r.objects = {"a.o"};
    r.output = "app";
    r.ltoCache = "lto-cache";
    auto compiled = [&](const Toolchain& tc) { return join(tc.compile(c, {"/p/a.cpp", "/p/a.o", "a.d"}).argv); };
    auto has = [](const std::string& s, std::string_view x) { return s.find(x) != std::string::npos; };

    GccInstall gi;
    gi.cc = "gcc";
    gi.cxx = "g++";
    gi.ar = "gcc-ar";
    gi.linker = "lld";    // the normal linker, which cannot read GCC's LTO objects
    CHECK_FALSE(makeGcc(gi)->supportsLto());  // none found
    gi.ltoLinker = "";    // GNU ld can
    auto tc = makeGcc(gi);
    CHECK(tc->supportsLto());
    CHECK(has(compiled(*tc), "-flto=auto -frandom-seed=/p/a.o"));
    std::string rsp = tc->link(l, r, "x.rsp").rspContent;
    CHECK(has(rsp, "-flto=auto\n-O2\n"));
    CHECK_FALSE(has(rsp, "-fuse-ld"));
    c.pathMapRoot = "/p";  // portable cache: the seed must not name the checkout
    CHECK(has(compiled(*tc), "-frandom-seed=/a.o"));
    c.pathMapRoot.clear();
    l.pathMapRoot = "/p";
    CHECK(has(tc->link(l, r, "x.rsp").rspContent, "-ffile-prefix-map=/p=."));
    l.pathMapRoot.clear();

    gi.family = Family::Clang;
    gi.linker = "mold";
    gi.ltoLinker = "lld";
    tc = makeGcc(gi);
    CHECK(has(compiled(*tc), "-flto=thin"));
    CHECK_FALSE(has(compiled(*tc), "-frandom-seed"));
    rsp = tc->link(l, r, "x.rsp").rspContent;
    CHECK(has(rsp, "-fuse-ld=lld\n-flto=thin\n-O2\n-Xlinker\n--thinlto-cache-dir=lto-cache\n"));
    CHECK_FALSE(tc->supportsFatLto());  // the version is unknown
    gi.version = "18.1.3";
    CHECK_FALSE(makeGcc(gi)->supportsFastCodegen());
    gi.codegenPlugin = "/c/lib/kestrel/tpde-plugin.so";
    CHECK(makeGcc(gi)->supportsFastCodegen());
    c.fastCodegen = true;
    CHECK(has(compiled(*makeGcc(gi)), " -fpass-plugin=/c/lib/kestrel/tpde-plugin.so"));
    c.fastCodegen = false;
    CHECK_FALSE(has(compiled(*makeGcc(gi)), "-fpass-plugin"));
    c.pgo = Pgo::Record;
    CHECK(has(compiled(*makeGcc(gi)), " -fprofile-generate"));
    l.recordProfile = true;
    CHECK(has(makeGcc(gi)->link(l, r, "x.rsp").rspContent, "-fprofile-generate\n"));
    l.recordProfile = false;
    c.pgo = Pgo::Use;
    c.profile = "pgo/1.profdata";
    CHECK(has(compiled(*makeGcc(gi)), " -fprofile-use=pgo/1.profdata"));
    CHECK_FALSE(has(compiled(*makeGcc(gi)), "-pgo-cold-func-opt"));  // new in Clang 19
    auto newer = gi;
    newer.version = "19.1.0";
    CHECK(has(compiled(*makeGcc(newer)), "-mllvm -pgo-cold-func-opt=optnone"));
    CHECK_FALSE(has(compiled(*msvc()), "1.profdata"));
    c.pgo = Pgo::Off;
    c.profile.clear();
    CHECK(makeGcc(gi)->supportsFatLto());
    c.fatLto = l.fatLto = true;  // objects for links with and without LTO
    CHECK(has(compiled(*tc), "-flto=thin -ffat-lto-objects"));
    CHECK(has(tc->link(l, r, "x.rsp").rspContent, "-ffat-lto-objects\n"));
    l.lto = Lto::Off;
    CHECK(has(tc->link(l, r, "x.rsp").rspContent, "-fuse-ld=mold\n-fno-lto\n"));
    c.pch = PchOptions{PchOptions::Mode::Create, "p.h", "p.h.gch"};
    CHECK_FALSE(has(compiled(*tc), "-flto"));
    c.pch.reset();
    c.fatLto = l.fatLto = false;
    l.lto = Lto::Full;
    CHECK_FALSE(has(tc->link(l, r, "x.rsp").rspContent, "thinlto-cache-dir"));
    l.lto = Lto::Off;
    CHECK(has(tc->link(l, r, "x.rsp").rspContent, "-fuse-ld=mold"));

    l.lto = Lto::Thin;
    CHECK(msvc()->supportsLto());
    CHECK(has(compiled(*msvc()), " /GL"));
    CHECK(has(msvc()->link(l, r, "x.rsp").rspContent, "/LTCG\r\n"));
    CHECK(has(join(msvc()->archive({{"a.obj"}, "a.lib", false, Lto::Thin}, "x.rsp").argv), " /LTCG "));
    CHECK_FALSE(clangCl(false)->supportsLto());  // link.exe cannot read bitcode
    CHECK(clangCl(true)->supportsLto());
    CHECK(has(compiled(*clangCl(true)), " -flto=thin"));
    CHECK(has(clangCl(true)->link(l, r, "x.rsp").rspContent, "/lldltocache:lto-cache"));
}

TEST_CASE("Clang 21 and later: no source checksums in debug info, so comment edits need no compile") {
    CompileOptions o;
    auto flagged = [&](Family family, const char* version) {
        GccInstall gi;
        gi.family = family;
        gi.version = version;
        const auto argv = makeGcc(gi)->compile(o, {"/p/a.cpp", "/p/a.o", "a.d"}).argv;
        return std::ranges::find(argv, "-gsrc-hash=none") != argv.end();
    };
    o.debugInfo = DebugInfo::Embedded;
    CHECK(flagged(Family::Clang, "21.1.0"));
    CHECK(flagged(Family::Clang, "23.1.7"));
    CHECK_FALSE(flagged(Family::Clang, "18.1.3"));
    CHECK_FALSE(flagged(Family::Gcc, "23.1.0"));
    o.debugInfo = DebugInfo::None;
    CHECK_FALSE(flagged(Family::Clang, "23.1.7"));
    o.debugInfo = DebugInfo::Lines;
    CHECK(flagged(Family::Clang, "23.1.7"));
    CHECK(std::ranges::contains(makeGcc(GccInstall{})->compile(o, {"/p/a.cpp", "/p/a.o", "a.d"}).argv, "-g1"));
    CHECK(std::ranges::contains(makeClangCl(ClangClInstall{})->compile(o, {"C:/p/a.cpp", "C:/p/a.obj", ""}).argv, "-gline-tables-only"));
    CHECK(std::ranges::contains(makeMsvc(MsvcInstall{})->compile(o, {"C:/p/a.cpp", "C:/p/a.obj", ""}).argv, "/Z7"));
    o.debugInfo = DebugInfo::Embedded;
    for (const char* version : {"20.1.8", "23.1.7"}) {
        ClangClInstall ci;
        ci.version = version;
        const auto argv = makeClangCl(ci)->compile(o, {"C:/p/a.cpp", "C:/p/a.obj", ""}).argv;
        CHECK(std::ranges::contains(argv, std::string_view(version).starts_with("23") ? "-gsrc-hash=none" : "-gsrc-hash=sha256"));
    }
}

TEST_CASE("full links carry no timestamp, so the cache can keep them") {
    LinkOptions l;  // Debug, not deterministic
    LinkRequest r;
    r.output = "app.exe";
    CHECK(clangCl(true)->link(l, r, "x.rsp").rspContent.find("/Brepro") != std::string::npos);
    CHECK(clangCl(false)->link(l, r, "x.rsp").rspContent.find("/Brepro") == std::string::npos);
    for (const bool release : {false, true}) {
        l.optimize = release ? Optimize::Speed : Optimize::None;
        l.lto = release ? Lto::Off : Lto::Thin;
        const auto inv = msvc()->link(l, r, "x.rsp");
        CHECK(inv.rspContent.find("/Brepro") != std::string::npos);
        CHECK(inv.removeOutputFirst);  // link.exe would update the old PDB
    }
}

TEST_CASE("C++20 modules: what each compiler is told") {
    CompileOptions o = debugOpts();
    ModuleOptions m{ModuleOptions::Unit::Interface, "a.b:p", "out/p", {{"c", "out/c"}, {"std", "out/std"}}, "p.map"};
    o.modules = m;
    const auto argv = [&](const Toolchain& tc) { return join(tc.compile(o, {"p.cppm", "p.o", "p.d"}).argv); };

    CHECK(argv(*msvc()).contains(" /interface /ifcOutput out/p /reference c=out/c /reference std=out/std "));
    CHECK(argv(*gcc()).contains(" -fmodule-mapper=p.map -Mno-modules -x c++ "));
    CHECK(gcc()->moduleMap(m) == "a.b:p out/p\nc out/c\nstd out/std\n");
    const std::string cl = argv(*clangCl(true));
    // The sources go into the BMI, or importers get wrong line numbers after a comment edit.
    CHECK(cl.contains(" -fmodule-output=out/p -Xclang -fmodules-embed-all-files -fmodule-file=c=out/c -fmodule-file=std=out/std -x c++-module "));
    CHECK_FALSE(cl.contains("/TP"));

    o.modules->unit = ModuleOptions::Unit::InternalPartition;
    CHECK(argv(*msvc()).contains(" /internalPartition /ifcOutput out/p "));
    o.modules = ModuleOptions{ModuleOptions::Unit::None, "", "", {{"c", "out/c"}}, "x.map"};
    CHECK_FALSE(argv(*msvc()).contains("/ifcOutput"));
    CHECK(argv(*clangCl(true)).contains(" -fmodule-file=c=out/c -x c++ "));
}

TEST_CASE("MSVC import std: environment names match in any case") {
    MsvcInstall mi;
    mi.env = {{"VCTOOLSINSTALLDIR", "C:/no-such-folder"}};
    CompileOptions o;
    o.cxxStd = CxxStd::Cxx23;
    const auto src = makeMsvc(mi)->stdModuleSource(o);
    REQUIRE_FALSE(src);
    CHECK(src.error().find("does not exist") != std::string::npos);
}
