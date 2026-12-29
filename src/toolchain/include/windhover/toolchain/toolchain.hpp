// Compiler and linker abstraction (Doc 4 §4.A.7, §4.B.3; Doc 8).
//
// A Toolchain maps compiler-neutral options to the exact argv of one
// discovered compiler/linker installation. It never runs anything during a
// build; it only produces command lines (the executor runs them).
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/toolchain/platform.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace windhover::toolchain {

using diag::Result;

enum class Family : std::uint8_t { Msvc, ClangCl, Clang, Gcc };
[[nodiscard]] std::string_view toString(Family) noexcept;

// Asm: assembly that goes through the C preprocessor (.S, .s).
enum class Language : std::uint8_t { C, Cxx, ObjC, ObjCxx, Asm };
// In progress lines: "CC", "CXX", "OBJC", "OBJCXX", "ASM".
[[nodiscard]] constexpr const char* label(Language l) noexcept {
    switch (l) {
        case Language::C: return "CC";
        case Language::Cxx: return "CXX";
        case Language::ObjC: return "OBJC";
        case Language::ObjCxx: return "OBJCXX";
        case Language::Asm: return "ASM";
    }
    return "CC";
}
enum class CxxStd : std::uint8_t { Cxx11, Cxx14, Cxx17, Cxx20, Cxx23, Cxx26 };
enum class CStd : std::uint8_t { C11, C17, C23 };
enum class Optimize : std::uint8_t { None, Size, Speed, Max };
// Split (Doc 19 P2): GCC/Clang keep most DWARF in a .dwo next to each object
// (-gsplit-dwarf), so links read far less; elsewhere the same as Embedded.
enum class DebugInfo : std::uint8_t { None, Lines, Embedded, Split };
enum class Runtime : std::uint8_t { Dynamic, DynamicDebug, Static, StaticDebug };
// Link-time optimization. Thin is Clang's ThinLTO; GCC and MSVC have one mode
// and use it for both.
enum class Lto : std::uint8_t { Off, Thin, Full };
enum class Warnings : std::uint8_t { Off, Default, High, Max };
enum class Subsystem : std::uint8_t { Console, Windows };

[[nodiscard]] constexpr bool isDebugRuntime(Runtime r) noexcept {
    return r == Runtime::DynamicDebug || r == Runtime::StaticDebug;
}

// How a compile reports the headers it read.
enum class DepsStyle : std::uint8_t {
    MsvcShowIncludes,  // /showIncludes on stdout; Ninja `deps = msvc`
    GccDepfile,        // -MD -MF <file>; Ninja `deps = gcc`
};

// Response files: MSVC tools accept UTF-16LE with a BOM, which keeps non-ASCII
// paths intact regardless of the ANSI code page (Doc 8 §8.4).
enum class RspEncoding : std::uint8_t { Utf8, Utf16LeBom };

struct IncludeDir {
    std::string path;
    bool external = false;  // /external:I or -isystem: warnings suppressed
    friend bool operator==(const IncludeDir&, const IncludeDir&) = default;
};

// Precompiled header use (Doc 8 §8.6). `header` is the force-included
// header; `file` the .pch (MSVC) or .gch (GCC/Clang find it next to
// `header`, so `file` is `header` + ".gch").
struct PchOptions {
    enum class Mode : std::uint8_t { Create, Use } mode = Mode::Use;
    std::string header;
    std::string file;
    // Compile the header's inline functions once, into the PCH's object, where
    // there is one (clang-cl, without optimization). Only for standard headers: a project's inline
    // function may call code that a user of the PCH does not link.
    bool codegen = false;
    // Where Naming::pchExtends: the precompiled header that this one adds to (its header, or
    // its file where pchHasObject). Its contents are not read or stored again.
    std::string base{};
    // Use (GCC): a header to include right after it, with the defines it was not made with
    // (Naming::pchDefinesAfter).
    std::string defines{};
};

// C++20 modules in one compile, the standard library's (`import std;`, Doc 18
// L7) included: what it exports, and the BMIs of what it may import.
struct ModuleOptions {
    enum class Unit : std::uint8_t { None, Interface, InternalPartition } unit = Unit::None;
    std::string name{};  // of an Interface or InternalPartition: "std", "app.core:part"
    std::string bmi{};   // the BMI this compile writes for it, next to the object
    std::vector<std::pair<std::string, std::string>> imports{};  // module and BMI, indirect ones too
    std::string mapFile{};  // GCC: the file with moduleMap()
};

// The way from `dir`, a folder under `root`, to the root: "../..".
[[nodiscard]] std::string upFrom(std::string_view dir, std::string_view root);

// Profile-guided optimization (`wind pgo`): make a program that records
// what runs, or optimize by such a record.
enum class Pgo : std::uint8_t { Off, Record, Use };

struct CompileOptions {
    Language language = Language::Cxx;
    CxxStd cxxStd = CxxStd::Cxx20;
    std::optional<CStd> cStd;
    Optimize optimize = Optimize::None;
    DebugInfo debugInfo = DebugInfo::Embedded;
    Runtime runtime = Runtime::DynamicDebug;
    Warnings warnings = Warnings::Default;
    bool warningsAsErrors = false;
    bool exceptions = true;
    bool rtti = true;
    bool conformance = true;
    bool utf8 = true;
    bool deterministic = false;
    bool positionIndependent = false;  // POSIX: objects that may end up in a shared library
    Lto lto = Lto::Off;
    bool fatLto = false;  // with lto: also ordinary code, for links without LTO (supportsFatLto())
    std::vector<std::string> defines;  // "NAME" or "NAME=VALUE", final order
    std::vector<IncludeDir> includes;  // final search order
    std::vector<std::string> extraFlags;  // compile_options, appended last
    std::optional<PchOptions> pch;        // C++ only
    std::optional<ModuleOptions> modules;  // C++ only
    bool fastCodegen = false;  // TPDE instead of LLVM's code generator; only where supportsFastCodegen()
    Pgo pgo = Pgo::Off;    // only where supportsPgo()
    std::string profile;   // Pgo::Use: the .profdata file
    // Portable cache mode (Doc 7 §7.6): paths under this folder are written
    // relative to it in the outputs (debug info, __FILE__). Empty: off.
    std::string pathMapRoot;
    // Clang -ftime-trace (`build --time-trace`): a <object stem>.json trace
    // next to each object. Ignored by GCC and MSVC.
    bool timeTrace = false;

    // The settings that differ from `o`, apart from the language and PCH
    // (pch_reuse_from requires none), e.g. {"defines", "position-independent code (-fPIC)"}.
    [[nodiscard]] std::vector<std::string> differencesFrom(const CompileOptions& o) const;
};

struct CompileRequest {
    std::string source;
    std::string object;
    std::string depfile;  // used by DepsStyle::GccDepfile
};

struct CompileInvocation {
    std::vector<std::string> argv;  // argv[0] is the absolute compiler path
    DepsStyle depsStyle = DepsStyle::GccDepfile;
    std::vector<std::string> implicitOutputs;  // e.g. the .dwo of a split-DWARF compile
};

enum class BinaryKind : std::uint8_t { Executable, SharedLibrary };

struct LinkOptions {
    BinaryKind kind = BinaryKind::Executable;
    Optimize optimize = Optimize::None;  // Release-style link opts when != None
    DebugInfo debugInfo = DebugInfo::Embedded;
    Runtime runtime = Runtime::DynamicDebug;
    Subsystem subsystem = Subsystem::Console;
    bool deterministic = false;
    bool defaultSystemLibs = true;
    Lto lto = Lto::Off;
    bool fatLto = false;  // some of the objects were compiled with fatLto
    bool recordProfile = false;  // some of the objects were compiled with Pgo::Record
    std::string pathMapRoot;  // as in CompileOptions: LTO links write debug info
    std::vector<std::string> extraFlags;  // link_options
};

struct LinkRequest {
    std::vector<std::string> objects;
    std::vector<std::string> libraries;  // paths to libraries or bare names ("user32.lib", "m")
    std::string output;
    std::string importLib;  // MSVC shared libraries only
    std::string pdb;        // MSVC only; empty: no PDB
    std::string soname;     // ELF shared libraries
    std::string ltoCache{};  // folder for ThinLTO's per-module results
    bool oneOfMany = false;  // a small program that is linked together with many others
    std::string defFile{};  // MSVC: the symbols to export (component builds); empty: none
};

struct ArchiveRequest {
    std::vector<std::string> objects;
    std::string output;
    bool deterministic = false;  // determinism = "strict"
    Lto lto = Lto::Off;
};

// A tool invocation whose arguments are passed through a response file.
struct RspInvocation {
    std::vector<std::string> argv;  // contains "@<rspPath>" where the response file goes
    std::string rspContent;          // UTF-8; encoded with rspEncoding() when written
    std::vector<std::string> implicitOutputs;  // e.g. .exp, .ilk
    bool removeOutputFirst = false;  // ar updates archives in place; start from scratch
};

struct ToolFingerprint {
    fp::Hash256 hash;           // covers binaries, version, target, environment
    std::string version;        // e.g. "19.44.35207" or "13.3.0"
    std::string targetTriple;   // e.g. "x86_64-pc-windows-msvc"
};

// File naming conventions of the target platform.
struct Naming {
    std::string objectSuffix;      // ".obj" / ".o"
    std::string executableSuffix;  // ".exe" / ""
    std::string staticPrefix, staticSuffix;  // "" ".lib" / "lib" ".a"
    std::string sharedPrefix, sharedSuffix;  // "" ".dll" / "lib" ".so"
    bool hasImportLibs = false;    // Windows DLLs produce an import library
    std::string importSuffix;      // ".lib"
    std::string pchSuffix;         // ".pch" / ".gch" (appended to the header name for GCC/Clang)
    bool pchHasObject = false;     // MSVC: creating a PCH also produces an object to link (unless it adds to another one)
    bool pchExtends = false;       // Clang: a PCH can add to another one (PchOptions::base)
    std::string importPrefix{};    // "" / "lib" (MinGW)
    // GCC refuses a precompiled header when a name it has read, even in lines it skipped, is now a macro
    // from the command line: defines that change nothing in its headers have to come after it.
    bool pchDefinesAfter = false;
    std::string pchEnd{};          // last lines of the PCH headers Windhover writes (GccInstall::pchPlugin)
};

// What a package manager needs to build dependencies with the same compiler
// as the project (Doc 9 §9.5).
struct PackageBuildInfo {
    std::string cc, cxx;             // absolute compiler paths (cl.exe for MSVC)
    std::string arch;                // vcpkg architecture: "x64", "arm64", "x86"
    std::string system;              // "windows", "linux", "osx", "ios", "android", "mingw", ...
    std::string msvcToolsetVersion;  // MSVC only: "14.44"
    std::string vsInstallPath;       // MSVC only
    Platform platform{};
    std::string triple{}, sdk{}, minVersion{};  // of another platform: its target, NDK or SDK, and oldest system
    std::vector<std::string> flags{}, linkFlags{};  // that every compile and link gets there
};

class Toolchain {
public:
    virtual ~Toolchain() = default;

    [[nodiscard]] virtual Family family() const noexcept = 0;
    [[nodiscard]] virtual const ToolFingerprint& fingerprint() const noexcept = 0;
    [[nodiscard]] virtual const Naming& naming() const noexcept = 0;
    // Whether a precompiled header with these options can add to another one. Without /permissive-,
    // clang-cl before C++20 parses templates late, and Clang 23 crashes when both hold such templates.
    [[nodiscard]] bool pchExtends(const CompileOptions& o) const noexcept {
        return naming().pchExtends && (family() != Family::ClangCl || o.conformance || o.cxxStd >= CxxStd::Cxx20);
    }
    // The system it builds for.
    [[nodiscard]] virtual Platform platform() const { return platformOfTriple(fingerprint().targetTriple); }
    // Options that every compile and link needs, for checks that run the C compiler themselves.
    [[nodiscard]] virtual std::vector<std::string> platformFlags() const { return {}; }
    // Folders with DLLs of the compiler's own that programs load (MinGW).
    [[nodiscard]] virtual std::vector<std::string> runtimeDllDirs() const { return {}; }
    [[nodiscard]] virtual RspEncoding rspEncoding() const noexcept = 0;

    // The complete environment compile and link processes must run with
    // (the captured vcvars environment for MSVC). Empty: inherit.
    [[nodiscard]] virtual const std::vector<std::pair<std::string, std::string>>& environment() const noexcept = 0;

    // The localized /showIncludes prefix (MSVC); empty for other families.
    [[nodiscard]] virtual std::string showIncludesPrefix() const { return {}; }

    // Where the compiler finds <windows.h>, <unistd.h> and the like, in search order. Empty: not known.
    [[nodiscard]] virtual std::vector<std::string> systemIncludeDirs() const { return {}; }

    [[nodiscard]] virtual PackageBuildInfo packageBuildInfo() const = 0;

    // One line for `doctor` and logs.
    [[nodiscard]] virtual std::string describe() const = 0;
    // Extra lines for `wind doctor`.
    [[nodiscard]] virtual std::vector<std::pair<std::string, std::string>> details() const = 0;

    [[nodiscard]] virtual CompileInvocation compile(const CompileOptions&, const CompileRequest&) const = 0;
    // The source of the standard library module for these options (libc++'s
    // std.cppm, MSVC's std.ixx), or why this toolchain cannot provide one.
    [[nodiscard]] virtual std::expected<std::string, std::string> stdModuleSource(const CompileOptions&) const {
        return std::unexpected("this toolchain does not support import std");
    }
    // True when this compiler and a linker here can do link-time optimization
    // together. GCC and Clang probe it once, on the first call.
    [[nodiscard]] virtual bool supportsLto() const = 0;
    // True when one object can serve links with and without LTO, and
    // precompiled headers do not depend on LTO.
    [[nodiscard]] virtual bool supportsFatLto() const { return false; }
    // Windhover Clang on ELF: can leave out functions that another object defines
    // (-kestrel-skip-functions). Runs the compiler on the first call.
    [[nodiscard]] virtual bool supportsSharedFunctions() const { return false; }
    // shortcut: Clang's profiles only; GCC keeps one file per object, and clang-cl needs its runtime library on the link line.
    [[nodiscard]] virtual bool supportsFastCodegen() const { return false; }
    // The plugin that compiles single functions of a source; empty: none.
    [[nodiscard]] virtual std::string editPlugin() const { return {}; }
    [[nodiscard]] virtual bool supportsPgo() const { return false; }
    [[nodiscard]] virtual bool supportsModules() const { return true; }
    // File suffix of a module interface (BMI): ".pcm" (Clang), ".gcm" (GCC) or ".ifc" (MSVC).
    [[nodiscard]] virtual std::string bmiSuffix() const { return ".pcm"; }
    // The text of ModuleOptions::mapFile, which tells GCC where the BMIs are.
    // The other compilers take the paths as options.
    [[nodiscard]] virtual std::optional<std::string> moduleMap(const ModuleOptions&) const { return std::nullopt; }
    [[nodiscard]] virtual RspInvocation link(const LinkOptions&, const LinkRequest&,
                                             const std::string& rspPath) const = 0;
    [[nodiscard]] virtual RspInvocation archive(const ArchiveRequest&, const std::string& rspPath) const = 0;
};

struct DiscoveryRequest {
    std::vector<std::string> prefer;     // manifest [toolchain].prefer, may be empty
    std::filesystem::path stateDir;      // <project>/.windhover (toolchain cache lives here)
    bool refresh = false;                // ignore cached discovery results
    // GCC/Clang on ELF (manifest [toolchain].linker, env WINDHOVER_LINKER):
    // "auto"/"" probes mold, lld, gold in that order; "bfd" keeps the compiler default.
    std::string linker;
    // The system to build for, from platformName(); empty: this machine.
    std::string platform{};
    PlatformSettings settings{};  // its [platform.<name>] table
};

// Windhover Clang: the tuned Clang build that Windhover ships (tools/clang-fork):
// upstream Clang source, built with CS-PGO + ThinLTO and the mimalloc allocator, so it compiles
// faster and produces the same code. Family Clang; toolchain name
// "windhover-clang". It comes first in the default order where it is offered.
#ifdef _WIN32
inline constexpr std::string_view kTunedClangVersion = "23.1.7-3";
#else
inline constexpr std::string_view kTunedClangVersion = "23.1.7-5";
#endif
// True on hosts with a published Windhover Clang (Linux x64).
[[nodiscard]] bool tunedClangOffered() noexcept;
// Its install folder (holding bin/clang++): $WINDHOVER_CLANG_DIR, else
// $XDG_DATA_HOME/windhover/clang/<version> (~/.local/share/...).
[[nodiscard]] std::optional<std::filesystem::path> tunedClangDir();
// The vcpkg that `wind add` downloads when the machine has none.
[[nodiscard]] std::optional<std::filesystem::path> ownVcpkgDir();
// The NuGet packages that projects use, by id and version.
[[nodiscard]] std::optional<std::filesystem::path> ownNugetDir();
// The toolchain families discover() tries, in order: [toolchain] prefer,
// overridden by $WINDHOVER_TOOLCHAIN, else the platform default.
[[nodiscard]] std::vector<std::string> discoveryOrder(const std::vector<std::string>& prefer);

// Finds and fingerprints the toolchain to use (Doc 8 §8.1). Results are cached
// in `stateDir/toolchains/` and cheaply re-validated by file stats.
[[nodiscard]] Result<std::unique_ptr<Toolchain>> discover(const DiscoveryRequest& req);

// Factories used by discover() and by tests (which construct toolchains with
// fixed paths and fingerprints so argv golden tests need no installation).
struct MsvcInstall {
    std::string clPath, linkPath, libPath;
    std::string version;  // cl version, e.g. "19.44.35207"
    std::string vcToolsVersion;
    std::string windowsSdkVersion;
    std::string installationPath;
    std::string showIncludesPrefix = "Note: including file:";
    std::vector<std::pair<std::string, std::string>> env;
    fp::Hash256 fingerprint;
};
[[nodiscard]] std::unique_ptr<Toolchain> makeMsvc(MsvcInstall install);

// clang-cl (Doc 12 M4): the MSVC environment, headers, libraries and ABI, with
// LLVM's compiler, and lld-link / llvm-lib where they are installed.
struct ClangClInstall {
    MsvcInstall msvc;  // environment, SDK, cl.exe (vcpkg ports keep building with it)
    std::string clangClPath, linkerPath, archiverPath;
    bool lldLink = false;  // linkerPath is lld-link (no incremental linking)
    std::string version;   // clang version, e.g. "19.1.5"
    fp::Hash256 fingerprint;
};
[[nodiscard]] std::unique_ptr<Toolchain> makeClangCl(ClangClInstall install);

struct GccInstall {
    Family family = Family::Gcc;  // Gcc or Clang
    std::string cc, cxx, ar;
    std::string version;
    std::string targetTriple;
    std::string linker;  // -fuse-ld value ("mold", "lld", "gold"); empty: the compiler default
    // The same for LTO links, which need a linker that reads this compiler's
    // LTO objects (lld cannot read GCC's). Unset: there is none.
    std::optional<std::string> ltoLinker;
    // GCC: the plugin that instantiates a precompiled header's templates while
    // GCC makes it (src/toolchain/gcc/pch_plugin.cpp); empty: it does not work here.
    std::string pchPlugin;
    std::string codegenPlugin;  // Windhover Clang on Linux ships TPDE as a plugin; empty: none
    std::string editPlugin;     // the same for tools/clang-fork/edit
    std::vector<std::string> includeDirs;  // the compiler's own, for C++
    fp::Hash256 fingerprint;
    // Another platform, or a Mac's own: options for every compile and link, and for links alone.
    std::vector<std::string> flags{}, linkFlags{};
    int clangMajor = 0;  // where `version` is not Clang's own (Apple, Emscripten); 0: take it from there
    std::string sdk{}, sdkVersion{}, minVersion{};
    std::vector<std::string> runtimeDllDirs{};  // MinGW: of libstdc++-6.dll and the like
    Platform platform{};  // os empty: from targetTriple
};
[[nodiscard]] std::unique_ptr<Toolchain> makeGcc(GccInstall install);

// Serializes a response file in the toolchain's encoding.
// vcpkg architecture and system names for a target triple
// ("x86_64-pc-windows-msvc" -> {"x64", "windows"}).
[[nodiscard]] std::pair<std::string, std::string> vcpkgArchAndSystem(std::string_view targetTriple);

// "23.1.7-3" -> 23.
[[nodiscard]] int majorVersion(std::string_view version);

// The object that every incremental link.exe link gets. link.exe books the free
// space of .pdata on the function with the highest address. When that one's
// object changes after another object did, it clears this space at the wrong
// place and wipes the sections behind .pdata (LNK1136). This function never changes.
[[nodiscard]] std::string msvcLastFunctionObject();

[[nodiscard]] std::string encodeRsp(std::string_view utf8, RspEncoding enc);

// Quotes one response-file argument (MSVC and GCC both use Windows-style
// quoting with backslash escapes inside @files; GCC also accepts it).
[[nodiscard]] std::string rspQuote(std::string_view arg, Family family);

}  // namespace windhover::toolchain
