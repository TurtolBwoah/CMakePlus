// `cfg` expressions for [[target.X.when]] blocks (Doc 10 §10.3).
//
//   expr := pred | "all(" list ")" | "any(" list ")" | "not(" expr ")"
//   list := expr ("," expr)*          (empty lists allowed: all() = true, any() = false)
//   pred := key | key "=" string
//
// No variables, no loops: evaluation is a pure function of the context.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::manifest {

struct CfgExpr {
    enum class Kind : std::uint8_t { All, Any, Not, Flag, Equals };
    Kind kind = Kind::All;
    std::string key;    // Flag, Equals
    std::string value;  // Equals
    std::vector<CfgExpr> children;  // All, Any, Not (exactly one)
};

struct CfgContext {
    std::string os;         // "windows", "linux", "macos", "ios", "android", ... (toolchain::Platform::os)
    std::string arch;       // "x86_64", "aarch64", "arm", "wasm32", ...
    std::string config;     // "debug", "release", ...
    std::string toolchain;  // "msvc", "clang-cl", "clang", "gcc"
    bool debugAssertions = false;
};

// Keys known to the grammar. `env`, `feature` and `compiler_version` are part
// of the format but not implemented yet (E0004).
[[nodiscard]] bool isKnownCfgKey(std::string_view key) noexcept;

// Parses an expression. Errors carry code E0401 (syntax), E0402 (unknown key)
// or E0004, and `loc` with the column of the problem inside the string
// (`base` is the location of the string's first character).
[[nodiscard]] diag::Result<CfgExpr> parseCfg(std::string_view text, const diag::SourceLoc& base);

[[nodiscard]] bool evalCfg(const CfgExpr& e, const CfgContext& ctx);

// Canonical text form, e.g. all(os = "windows", config = "release").
[[nodiscard]] std::string toString(const CfgExpr& e);

}  // namespace cmakeplus::manifest
