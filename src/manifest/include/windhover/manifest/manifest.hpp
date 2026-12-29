// The windhover.toml manifest: typed, location-annotated AST (Doc 10).
//
// M1 implements the subset listed in Doc 16 §16.4. Keys of the full format-1
// schema that are not implemented yet are rejected with E0004 rather than
// being silently ignored.
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/manifest/cfg.hpp>

#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::manifest {

using diag::SourceLoc;

template <class T>
struct Located {
    T value{};
    SourceLoc loc;
};

using StringList = std::vector<Located<std::string>>;

enum class TargetType : std::uint8_t { Executable, Static, Shared, Object, Test };
enum class Optimize : std::uint8_t { None, Size, Speed, Max };
enum class DebugInfo : std::uint8_t { None, Lines, Embedded, Split };
enum class Runtime : std::uint8_t { Dynamic, DynamicDebug, Static, StaticDebug };
enum class Warnings : std::uint8_t { Off, Default, High, Max };
enum class Conformance : std::uint8_t { Off, On, ClangCl };  // ClangCl: on with clang-cl only
enum class Subsystem : std::uint8_t { Console, Windows };
enum class CxxStd : std::uint8_t { Cxx11, Cxx14, Cxx17, Cxx20, Cxx23, Cxx26 };
enum class CStd : std::uint8_t { C11, C17, C23 };
enum class Determinism : std::uint8_t { Off, Strict };
// How internal static libraries are built in a config (Doc 19 P8).
enum class LinkMode : std::uint8_t { Static, Component, Auto };
// Link-time optimization of a config's own targets.
enum class Lto : std::uint8_t { Off, Thin, Full };
enum class Codegen : std::uint8_t { Standard, Fast };
enum class CacheBackend : std::uint8_t { None, Sccache, Ccache, Windhover };
// Who may write to a shared [cache] remote (Doc 7 §7.10): auto = CI writes, developers read.
enum class CacheMode : std::uint8_t { Auto, ReadOnly, ReadWrite };

[[nodiscard]] std::string_view toString(TargetType) noexcept;
[[nodiscard]] std::string_view toString(Optimize) noexcept;
[[nodiscard]] std::string_view toString(DebugInfo) noexcept;
[[nodiscard]] std::string_view toString(Runtime) noexcept;
[[nodiscard]] std::string_view toString(Warnings) noexcept;
[[nodiscard]] std::string_view toString(Subsystem) noexcept;
[[nodiscard]] std::string_view toString(CxxStd) noexcept;
[[nodiscard]] std::string_view toString(CStd) noexcept;
[[nodiscard]] std::string_view toString(Determinism) noexcept;
[[nodiscard]] std::string_view toString(CacheBackend) noexcept;
[[nodiscard]] std::string_view toString(CacheMode) noexcept;

// Splits a package reference ("pkg:catch2::Catch2WithMain") into the port
// ("catch2") and a target selector ("Catch2WithMain", empty when only the port
// is named). The selector picks the package's CMake target whose name is the
// selector or ends with "::" + selector (Catch2::Catch2WithMain).
struct PackageRef {
    std::string port;
    std::string target;
    bool qualified = false;  // written with "pkg:"
};
[[nodiscard]] PackageRef parsePackageRef(std::string_view ref);

// Compile and link flags that may be private (top level of a target or the
// `private` subtable), public or interface (Doc 10 §10.3).
struct Usage {
    StringList includes;
    StringList defines;
    StringList compileOptions;
    StringList linkOptions;
    StringList linkLibraries;
};

struct Project {
    Located<std::string> name;
    std::optional<Located<std::string>> version;
    std::optional<Located<CxxStd>> cxxStd;
    std::optional<Located<CStd>> cStd;
};

// unity = { enabled = true, batch = 16 } in [configs.X] (Doc 8 §8.7).
struct UnitySettings {
    SourceLoc loc;
    std::optional<Located<bool>> enabled;
    std::optional<Located<std::int64_t>> batch;  // target files per unity chunk (average)
};

struct Config {
    Located<std::string> name;
    std::optional<Located<std::string>> inherits;
    std::optional<Located<Optimize>> optimize;
    std::optional<Located<DebugInfo>> debugInfo;
    std::optional<Located<Runtime>> runtime;
    std::optional<Located<Determinism>> determinism;
    StringList defines;
    std::optional<UnitySettings> unity;
    std::optional<Located<LinkMode>> linkMode;
    std::optional<Located<Lto>> lto;
    std::optional<Located<bool>> ltoTests;
    std::optional<Located<Codegen>> codegen;
    std::optional<Located<bool>> functionEdits;
};

struct Defaults {
    std::optional<Located<Warnings>> warnings;
    std::optional<Located<bool>> warningsAsErrors;
    std::optional<Located<bool>> exceptions;
    std::optional<Located<bool>> rtti;
    std::optional<Located<Conformance>> conformance;
    std::optional<Located<bool>> utf8;
    std::optional<Located<bool>> stdPch;  // std_pch of targets that set no PCH themselves
    std::optional<Located<bool>> projectPch;
};

struct When;

// [[target.X.configure]]: a header written from a CMake configure_file()
// template (#cmakedefine, @NAME@), with values from `defines` and from checks
// of what the compiler and the system have.
struct ConfigureSpec {
    Located<std::string> templ;  // relative to the manifest
    StringList defines;          // "NAME" (= 1) or "NAME=value"
    StringList checkHeaders;     // "sys/types.h": HAVE_SYS_TYPES_H if the compiler finds it
    StringList checkFunctions;   // "setenv": HAVE_SETENV if a C program that uses it links
    StringList checkLibraries;   // linked by checkFunctions, e.g. "m"
};

// [[target.X.generate]]: one generator step (Doc 10 §10.6), or a
// [[target.X.configure]] header (`configure` is set, `tool` is empty).
struct GenerateStep {
    Located<std::string> name;
    Located<std::string> tool;  // a [tools] entry or a host_tool target
    StringList args;            // with ${in:..} ${out:..} ${gen_dir} ${config}
    StringList outputs;         // relative to the target's generated directory
    std::optional<Located<bool>> publicHeaders;  // default false
    std::optional<Located<bool>> restat;         // default true
    std::optional<Located<bool>> cacheable;      // deterministic: Windhover's own cache may store the outputs
    StringList forEach;  // globs: one step per file, with ${item}, ${name} and ${stem} (see instantiate)
    std::optional<Located<std::string>> runtimeDir;  // also copy the outputs here, relative to the program
    std::optional<ConfigureSpec> configure;
};

// The step of one `for_each` file (relative to the manifest): ${item} becomes
// ${in:<file>}, ${name} its file name and ${stem} the name without extension.
[[nodiscard]] GenerateStep instantiate(const GenerateStep& step, const std::string& file);

// One ${...} placeholder in a generate argument.
struct Placeholder {
    enum class Kind : std::uint8_t { In, Out, GenDir, Config };
    Kind kind = Kind::In;
    std::string value;  // path for in/out
    std::size_t begin = 0, end = 0;  // byte range of "${...}" in the argument
};

// Splits out the placeholders of one argument; an unknown or malformed
// placeholder is an error message (E0601 at the caller).
[[nodiscard]] std::expected<std::vector<Placeholder>, std::string> findPlaceholders(std::string_view arg);
struct TargetOrigin;

// [target.X.test]: how `wind test` runs a type = "test" target.
struct TestSettings {
    SourceLoc loc;  // the [target.X.test] header
    StringList args;
    std::optional<Located<std::int64_t>> timeout;  // seconds
    std::optional<Located<std::string>> workingDir;  // relative to the manifest directory
    StringList labels;
    bool parallelCases = false;        // its test cases may run in several processes at once
    std::optional<StringList> inputs;  // every file and folder it reads: an unchanged pass may stand
};

struct Target {
    Located<std::string> name;
    Located<TargetType> type;
    StringList sources;
    StringList exclude;
    StringList deps;
    StringList publicDeps;
    std::optional<Located<std::string>> outputName;
    std::optional<Located<Subsystem>> subsystem;
    Usage privateUsage;
    Usage publicUsage;
    Usage interfaceUsage;
    std::optional<TestSettings> test;
    std::vector<When> whens;
    std::shared_ptr<const TargetOrigin> origin;  // nullptr: declared in the root manifest
    std::vector<GenerateStep> generates;
    std::optional<Located<bool>> hostTool;  // usable as a generate tool
    // Package references: "port", "port::Target" or "pkg:port[::Target]" (Doc 10 §10.3).
    StringList packages;
    StringList publicPackages;
    // Precompiled header (Doc 8 §8.6): a header relative to the target's
    // manifest, or the PCH of another target with the same compile options.
    std::optional<Located<std::string>> pch;
    std::optional<Located<std::string>> pchReuseFrom;
    // Precompiled standard headers (Doc 18 L6): the standard library headers
    // the target's sources include, force-included into every C++ compile.
    std::optional<Located<bool>> stdPch;
    // On top of std_pch: headers of the project that many sources include.
    std::optional<Located<bool>> projectPch;
    // `import std;` for this target's C++ sources (Doc 18 L7): windhover builds
    // the standard library module once per toolchain and flags.
    std::optional<Located<bool>> importStd;
    StringList unityExclude;  // sources compiled on their own in unity builds
};

// One [[target.X.when]] block: target keys that apply when `cfg` matches.
struct When {
    Located<std::string> cfgText;
    CfgExpr cfg;
    Target overlay;  // name copied from the target; type unused
    // List keys written as "=key" (replace instead of append), e.g. "defines",
    // "public.includes".
    std::vector<std::string> replaced;
};

// Applies the [[when]] blocks of `t` that match `ctx` (Doc 10 §10.4): lists
// append in file order (or replace for "=key"), scalars override; two
// matching blocks that set one scalar to different values are E0420.
[[nodiscard]] diag::Result<Target> applyWhens(const Target& t, const CfgContext& ctx);

// Where a target was declared, for targets from a workspace member manifest.
// Paths in the target are relative to `dir`; defaults and language standards
// come from the member manifest, falling back to the root's (Doc 10 §10.4).
struct TargetOrigin {
    std::string relDir;          // member directory relative to the root, '/'-separated
    std::filesystem::path dir;   // absolute member directory
    std::string manifestPath;    // display path, e.g. "libs/core/windhover.toml"
    Defaults defaults;           // merged: member over root
    std::optional<Located<CxxStd>> cxxStd;
    std::optional<Located<CStd>> cStd;
};

struct WorkspaceDecl {
    SourceLoc loc;  // the [workspace] header
    StringList members;         // directory globs relative to the root
    StringList defaultMembers;  // directories; empty = all members
};

// A loaded workspace member (filled by loadWorkspace).
struct Member {
    std::string relDir;
    std::string manifestPath;
    std::vector<std::string> targets;
};

// [tools.X]: an external program that generate steps may run.
struct ToolDecl {
    Located<std::string> name;
    StringList find;         // names searched on PATH, in order
    StringList extraInputs;  // files (relative to the root) whose changes rerun the steps
};

// Usage written by hand: [dependencies.X] `manual = {...}` for a vcpkg port, paths relative to
// the installed triplet root (Doc 9 §9.6 step 5), or `prebuilt = {...}`, relative to the manifest.
struct ManualUsage {
    SourceLoc loc;
    StringList includes;
    StringList defines;
    StringList libs;  // both configurations
    StringList libsDebug;
    StringList libsRelease;
};

// One entry of [dependencies]: a vcpkg port (Doc 9 §9.3, Doc 10 §10.3).
struct Dependency {
    Located<std::string> name;  // port name
    std::optional<Located<std::string>> version;  // version>= constraint; nullopt for "*"
    StringList features;
    std::optional<Located<bool>> defaultFeatures;
    StringList targets;  // explicit CMake targets to consume
    std::optional<Located<bool>> releaseInDebug;
    std::optional<Located<std::string>> platformText;  // cfg expression text
    std::optional<CfgExpr> platform;
    std::optional<ManualUsage> manual;
    std::optional<ManualUsage> prebuilt;  // a library that is already there, instead of a vcpkg port
    // A library installed on the system, described by pkg-config modules
    // ("freetype2") instead of a vcpkg port.
    StringList pkgConfig;
    std::optional<Located<bool>> link;  // false: headers only (the program loads the library itself)
    std::optional<Located<std::string>> conan;  // a Conan reference, "zlib/1.3.1"
    StringList options;                         // of the Conan package: "shared=True"
    std::optional<Located<std::string>> nuget;  // "Microsoft.Web.WebView2/1.0.4443.33"

    [[nodiscard]] bool fromVcpkg() const { return pkgConfig.empty() && !prebuilt && !conan && !nuget; }
};

enum class VcpkgManifestMode : std::uint8_t { Generated, User };
enum class Linkage : std::uint8_t { Static, Dynamic };

// [vcpkg] (Doc 9 §9.3).
struct VcpkgSettings {
    SourceLoc loc;
    std::optional<Located<VcpkgManifestMode>> manifest;
    std::optional<Located<std::string>> baseline;
    std::optional<Located<std::string>> root;  // path or "auto"
    StringList binarySources;
    std::optional<Located<Linkage>> linkage;
    std::optional<Located<bool>> releaseInDebug;
};

// [cache] (Doc 7 §7.11, Doc 12 M3): until windhover has its own action cache,
// compiles can run through a compiler cache used as a launcher.
struct CacheSettings {
    SourceLoc loc;
    std::optional<Located<CacheBackend>> backend;
    std::optional<Located<std::string>> program;  // explicit launcher path (relative to the root)
    // Shared backend (Doc 18 L2): s3://, gs://, azblob://, redis(s)://, http(s):// (WebDAV)
    // for sccache; http(s)://, redis(s)://, file:// for ccache.
    std::optional<Located<std::string>> remote;
    std::optional<Located<CacheMode>> mode;
    // windhover backend: keys and outputs free of the project root, so other
    // checkouts and CI share entries (Doc 7 §7.6). Default: on with a remote.
    std::optional<Located<bool>> portable;
};

struct ToolchainPrefs {
    StringList prefer;  // "msvc", "clang-cl", "clang", "gcc", "intel", "windhover-clang"
    // GCC/Clang on ELF: "auto" (default: mold, then lld, then gold, then bfd), or one of them.
    std::optional<Located<std::string>> linker;
    std::optional<Located<std::string>> platform;  // built for unless --platform says otherwise
};

// [platform.<name>]: a system Windhover does not know, or changes to one it knows.
struct PlatformDecl {
    Located<std::string> name;
    std::optional<Located<std::string>> target;      // triple
    std::optional<Located<std::string>> cc, cxx;     // names on PATH, or paths relative to the root
    std::optional<Located<std::string>> sysroot;     // relative to the root
    std::optional<Located<std::string>> minVersion;  // Apple: deployment target; Android: API level
    StringList flags;        // every compile and link
    StringList linkOptions;  // every link
    StringList runner;       // starts a program of this platform here
};

// An option("name", default, "help") of a windhover.build script.
struct ScriptOption {
    std::string name;
    std::string help;
    std::string value;
    std::string defaultValue;
    std::vector<std::string> choices;  // empty: any value of the default's type
};

struct Manifest {
    std::string path;  // as given to the parser; used in diagnostics
    std::filesystem::path dir;  // directory of the manifest (absolute)
    std::int64_t format = 0;
    Project project;
    std::vector<Config> configs;  // in declaration order
    Defaults defaults;
    ToolchainPrefs toolchain;
    std::vector<Target> targets;  // in declaration order (root first, then members)
    std::optional<WorkspaceDecl> workspace;
    std::vector<ToolDecl> tools;
    std::vector<PlatformDecl> platforms;
    std::vector<Dependency> dependencies;  // in declaration order
    std::optional<VcpkgSettings> vcpkg;
    std::optional<CacheSettings> cache;
    // Filled by loadWorkspace:
    std::vector<Member> members;
    std::vector<std::string> listedDirs;  // absolute directories listed while expanding member globs
    // Of the windhover.build scripts: their options, and as TOML what they
    // made. The TOML stands for everything a script looked at (files,
    // variables, programs), so it is part of the no-op key.
    std::vector<ScriptOption> options;
    std::string scriptOutput;
};

struct ParseOptions {
    // Check that deps name targets of this manifest. Off for workspace
    // manifests, whose deps may name targets of other members; loadWorkspace
    // checks them on the merged manifest.
    bool checkReferences = true;
};

// Parses and validates manifest text. All problems are reported to `diags`
// (it does not stop at the first one). Returns nullopt if any error occurred.
[[nodiscard]] std::optional<Manifest> parse(std::string_view text, std::string displayPath,
                                            diag::Diagnostics& diags, ParseOptions options = {});

// Checks deps between the targets of a (merged) manifest: E0201, E0203, E2001.
void validateTargetReferences(const Manifest& m, diag::Diagnostics& diags);

struct LoadedFile {
    std::string displayPath;  // relative to the root, '/'-separated
    std::string text;
};

// What a windhover.build script gets from outside.
struct ScriptInputs {
    std::map<std::string, std::string> options;  // -D name=value
    std::string os, arch;  // of the system to build for, as in CfgContext; empty: this machine
    bool quiet = false;  // no print(), and run() starts nothing (for a look at a project that is not being built)
    std::size_t maxSteps = 5'000'000;
};

// The project of one folder is described by windhover.toml, by a
// windhover.build script (docs/guide/scripting.md), or by both: then the script
// starts from what the TOML says.
[[nodiscard]] bool hasManifest(const std::filesystem::path& dir);

// Loads the manifest of `root` and, if it has a [workspace], every member
// manifest, and merges them into one Manifest: member targets are appended
// with their origin set (Doc 10). `files` receives every manifest read, for
// diagnostics rendering and the no-op key.
[[nodiscard]] std::optional<Manifest> loadWorkspace(const std::filesystem::path& root, diag::Diagnostics& diags,
                                                    std::vector<LoadedFile>& files, const ScriptInputs& inputs = {});

// Given the directory of the nearest manifest, returns the root of the
// workspace that lists it as a member (searching parent directories), or
// nullopt when it is not a member of any workspace.
[[nodiscard]] std::optional<std::filesystem::path> findWorkspaceRoot(const std::filesystem::path& manifestDir);

// Expands [workspace] members patterns ('*' and '?' within a path segment;
// no '**') to member directories relative to `root`, sorted. Directories
// that were listed go to `listed` (absolute). Errors (E0505) go to `diags`.
[[nodiscard]] std::vector<std::string> expandMembers(const std::filesystem::path& root, const StringList& patterns,
                                                     diag::Diagnostics& diags, std::vector<std::string>* listed);

// Reads and parses `<dir>/windhover.toml`.
[[nodiscard]] std::optional<Manifest> load(const std::filesystem::path& manifestFile,
                                           std::string displayPath, diag::Diagnostics& diags);

inline constexpr std::string_view kManifestName = "windhover.toml";
inline constexpr std::string_view kScriptName = "windhover.build";
// The file names of projects from when Windhover was called Kestrel or CMake+: read where the new ones are missing.
inline constexpr std::string_view kOldManifestNames[] = {"kestrel.toml", "cmakeplus.toml"};
inline constexpr std::string_view kOldScriptNames[] = {"kestrel.build", "cmakeplus.build"};
// The name that the manifest, or the script, of `dir` has or would have.
// The name for a project in `dir` that gives none: "My Game" -> "my-game".
[[nodiscard]] std::string nameOfFolder(const std::filesystem::path& dir);
[[nodiscard]] std::string_view manifestName(const std::filesystem::path& dir);
[[nodiscard]] std::string_view scriptName(const std::filesystem::path& dir);
inline constexpr std::int64_t kMaxFormat = 1;

}  // namespace windhover::manifest
