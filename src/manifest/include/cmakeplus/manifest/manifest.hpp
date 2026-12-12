// The cmakeplus.toml manifest: typed, location-annotated AST (Doc 10).
//
// M1 implements the subset listed in Doc 16 §16.4. Keys of the full format-1
// schema that are not implemented yet are rejected with E0004 rather than
// being silently ignored.
#pragma once

#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/manifest/cfg.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::manifest {

using diag::SourceLoc;

template <class T>
struct Located {
    T value{};
    SourceLoc loc;
};

using StringList = std::vector<Located<std::string>>;

enum class TargetType : std::uint8_t { Executable, Static, Shared, Test };
enum class Optimize : std::uint8_t { None, Size, Speed, Max };
enum class DebugInfo : std::uint8_t { None, Embedded };
enum class Runtime : std::uint8_t { Dynamic, DynamicDebug, Static, StaticDebug };
enum class Warnings : std::uint8_t { Off, Default, High, Max };
enum class Subsystem : std::uint8_t { Console, Windows };
enum class CxxStd : std::uint8_t { Cxx17, Cxx20, Cxx23, Cxx26 };
enum class CStd : std::uint8_t { C11, C17, C23 };
enum class Determinism : std::uint8_t { Off, Strict };

[[nodiscard]] std::string_view toString(TargetType) noexcept;
[[nodiscard]] std::string_view toString(Optimize) noexcept;
[[nodiscard]] std::string_view toString(DebugInfo) noexcept;
[[nodiscard]] std::string_view toString(Runtime) noexcept;
[[nodiscard]] std::string_view toString(Warnings) noexcept;
[[nodiscard]] std::string_view toString(Subsystem) noexcept;
[[nodiscard]] std::string_view toString(CxxStd) noexcept;
[[nodiscard]] std::string_view toString(CStd) noexcept;
[[nodiscard]] std::string_view toString(Determinism) noexcept;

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

struct Config {
    Located<std::string> name;
    std::optional<Located<std::string>> inherits;
    std::optional<Located<Optimize>> optimize;
    std::optional<Located<DebugInfo>> debugInfo;
    std::optional<Located<Runtime>> runtime;
    std::optional<Located<Determinism>> determinism;
    StringList defines;
};

struct Defaults {
    std::optional<Located<Warnings>> warnings;
    std::optional<Located<bool>> warningsAsErrors;
    std::optional<Located<bool>> exceptions;
    std::optional<Located<bool>> rtti;
    std::optional<Located<bool>> conformance;
    std::optional<Located<bool>> utf8;
};

struct When;

// [target.X.test]: how `cmakeplus test` runs a type = "test" target.
struct TestSettings {
    SourceLoc loc;  // the [target.X.test] header
    StringList args;
    std::optional<Located<std::int64_t>> timeout;  // seconds
    std::optional<Located<std::string>> workingDir;  // relative to the manifest directory
    StringList labels;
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
    std::vector<When> whens;  // [[target.X.when]] blocks, in file order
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

struct ToolchainPrefs {
    StringList prefer;  // "msvc", "clang-cl", "clang", "gcc"
};

struct Manifest {
    std::string path;  // as given to the parser; used in diagnostics
    std::filesystem::path dir;  // directory of the manifest (absolute)
    std::int64_t format = 0;
    Project project;
    std::vector<Config> configs;  // in declaration order
    Defaults defaults;
    ToolchainPrefs toolchain;
    std::vector<Target> targets;  // in declaration order
};

// Parses and validates manifest text. All problems are reported to `diags`
// (it does not stop at the first one). Returns nullopt if any error occurred.
[[nodiscard]] std::optional<Manifest> parse(std::string_view text, std::string displayPath,
                                            diag::Diagnostics& diags);

// Reads and parses `<dir>/cmakeplus.toml`.
[[nodiscard]] std::optional<Manifest> load(const std::filesystem::path& manifestFile,
                                           std::string displayPath, diag::Diagnostics& diags);

inline constexpr std::string_view kManifestName = "cmakeplus.toml";
inline constexpr std::int64_t kMaxFormat = 1;

}  // namespace cmakeplus::manifest
