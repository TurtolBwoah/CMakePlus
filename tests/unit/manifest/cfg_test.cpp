#include "catch_amalgamated.hpp"

#include <cmakeplus/manifest/cfg.hpp>
#include <cmakeplus/manifest/manifest.hpp>

using namespace cmakeplus;
using namespace cmakeplus::manifest;

namespace {
CfgExpr parseOk(std::string_view text) {
    auto r = parseCfg(text, {});
    if (!r) UNSCOPED_INFO(r.error().code << ": " << r.error().message);
    REQUIRE(r.has_value());
    return *r;
}

std::string errCode(std::string_view text) {
    auto r = parseCfg(text, {});
    REQUIRE_FALSE(r.has_value());
    return r.error().code;
}

CfgContext winRelease() {
    CfgContext c;
    c.os = "windows";
    c.arch = "x86_64";
    c.config = "release";
    c.toolchain = "msvc";
    c.debugAssertions = false;
    return c;
}

std::optional<Manifest> parseManifest(std::string_view text) {
    diag::Diagnostics d;
    auto m = parse(text, "cmakeplus.toml", d);
    for (const auto& e : d.items()) UNSCOPED_INFO(e.code << ": " << e.message);
    REQUIRE(m.has_value());
    return m;
}

std::vector<std::string> values(const StringList& l) {
    std::vector<std::string> v;
    for (const auto& x : l) v.push_back(x.value);
    return v;
}
}  // namespace

TEST_CASE("cfg flags and equality evaluate against the context") {
    const auto ctx = winRelease();
    CHECK(evalCfg(parseOk("windows"), ctx));
    CHECK_FALSE(evalCfg(parseOk("linux"), ctx));
    CHECK_FALSE(evalCfg(parseOk("unix"), ctx));
    CHECK_FALSE(evalCfg(parseOk("debug_assertions"), ctx));
    CHECK(evalCfg(parseOk(R"(config = "release")"), ctx));
    CHECK(evalCfg(parseOk(R"(toolchain = "msvc")"), ctx));
    CHECK_FALSE(evalCfg(parseOk(R"(arch = "aarch64")"), ctx));

    // The flags that hold on each system.
    const std::pair<const char*, std::vector<std::string>> kSystems[] = {
        {"linux", {"linux", "unix"}}, {"macos", {"macos", "apple", "unix"}}, {"ios", {"ios", "apple", "unix"}},
        {"tvos", {"apple", "unix"}}, {"android", {"android", "unix"}}, {"freebsd", {"unix"}},
        {"emscripten", {"wasm", "unix"}}, {"wasi", {"wasm"}}, {"none", {}}};
    for (const auto& [os, expected] : kSystems) {
        CfgContext c;
        c.os = os;
        c.arch = c.os == "emscripten" || c.os == "wasi" ? "wasm32" : "aarch64";
        std::vector<std::string> on;
        for (const char* flag : {"windows", "linux", "macos", "ios", "android", "wasm", "apple", "unix"})
            if (evalCfg(parseOk(flag), c)) on.emplace_back(flag);
        INFO(os);
        CHECK(on == expected);
    }
}

TEST_CASE("cfg combinators nest") {
    const auto ctx = winRelease();
    CHECK(evalCfg(parseOk(R"(all(windows, config = "release"))"), ctx));
    CHECK_FALSE(evalCfg(parseOk(R"(all(windows, config = "debug"))"), ctx));
    CHECK(evalCfg(parseOk(R"(any(linux, not(debug_assertions)))"), ctx));
    CHECK(evalCfg(parseOk("all()"), ctx));
    CHECK_FALSE(evalCfg(parseOk("any()"), ctx));
    CHECK(evalCfg(parseOk(R"( all ( windows , any ( toolchain = "gcc" , toolchain = "msvc" ) ) )"), ctx));
}

TEST_CASE("cfg canonical text round-trips") {
    const auto e = parseOk(R"(all(windows,not(config="debug")))");
    CHECK(toString(e) == R"(all(windows, not(config = "debug")))");
    CHECK(toString(parseOk(toString(e))) == toString(e));
}

TEST_CASE("cfg syntax errors") {
    CHECK(errCode("") == "E0401");
    CHECK(errCode("all(windows") == "E0401");
    CHECK(errCode("windows linux") == "E0401");
    CHECK(errCode("not(windows, linux)") == "E0401");
    CHECK(errCode("nand(windows)") == "E0401");
    CHECK(errCode(R"(config = release)") == "E0401");
    CHECK(errCode(R"(config = "release)") == "E0401");
    CHECK(errCode("config") == "E0401");
    CHECK(errCode(R"(windows = "yes")") == "E0401");
    CHECK(errCode("winodws") == "E0402");
    CHECK(errCode(R"(env = "CI")") == "E0004");
}

TEST_CASE("when blocks append lists and override scalars when they match") {
    auto m = parseManifest(R"(format = 1
[project]
name = "p"
[target.app]
type = "executable"
defines = ["BASE"]
public.includes = ["inc"]
[[target.app.when]]
cfg = "windows"
defines = ["WIN"]
link_libraries = ["user32"]
subsystem = "windows"
[[target.app.when]]
cfg = 'config = "release"'
defines = ["REL"]
output_name = "app-rel"
[[target.app.when]]
cfg = "linux"
defines = ["LINUX"]
)");
    const Target& t = m->targets[0];
    REQUIRE(t.whens.size() == 3);
    auto r = applyWhens(t, winRelease());
    REQUIRE(r.has_value());
    CHECK(values(r->privateUsage.defines) == std::vector<std::string>{"BASE", "WIN", "REL"});
    CHECK(values(r->privateUsage.linkLibraries) == std::vector<std::string>{"user32"});
    CHECK(values(r->publicUsage.includes) == std::vector<std::string>{"inc"});
    REQUIRE(r->subsystem);
    CHECK(r->subsystem->value == Subsystem::Windows);
    REQUIRE(r->outputName);
    CHECK(r->outputName->value == "app-rel");
    CHECK(r->whens.empty());

    CfgContext linuxDebug{"linux", "x86_64", "debug", "gcc", true};
    auto d = applyWhens(t, linuxDebug);
    REQUIRE(d.has_value());
    CHECK(values(d->privateUsage.defines) == std::vector<std::string>{"BASE", "LINUX"});
    CHECK_FALSE(d->subsystem);
    CHECK_FALSE(d->outputName);
}

TEST_CASE("=key in a when block replaces the list") {
    auto m = parseManifest(R"(format = 1
[project]
name = "p"
[target.lib]
type = "static"
sources = ["a.cpp", "b.cpp"]
defines = ["X"]
public.includes = ["inc"]
[[target.lib.when]]
cfg = "windows"
"=sources" = ["win.cpp"]
"=defines" = ["Y"]
public."=includes" = ["wininc"]
)");
    auto r = applyWhens(m->targets[0], winRelease());
    REQUIRE(r.has_value());
    CHECK(values(r->sources) == std::vector<std::string>{"win.cpp"});
    CHECK(values(r->privateUsage.defines) == std::vector<std::string>{"Y"});
    CHECK(values(r->publicUsage.includes) == std::vector<std::string>{"wininc"});
}

TEST_CASE("two matching when blocks with different scalars are E0420") {
    auto m = parseManifest(R"(format = 1
[project]
name = "p"
[target.app]
type = "executable"
[[target.app.when]]
cfg = "windows"
output_name = "a"
[[target.app.when]]
cfg = 'config = "release"'
output_name = "b"
[[target.app.when]]
cfg = "debug_assertions"
output_name = "c"
)");
    auto r = applyWhens(m->targets[0], winRelease());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == "E0420");
    // Only one of them matches in debug: no conflict.
    CfgContext linuxDebug{"linux", "x86_64", "debug", "gcc", true};
    auto d = applyWhens(m->targets[0], linuxDebug);
    REQUIRE(d.has_value());
    CHECK(d->outputName->value == "c");
}
