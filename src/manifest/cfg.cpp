#include <cmakeplus/manifest/cfg.hpp>

#include <array>
#include <format>

namespace cmakeplus::manifest {

namespace {

constexpr std::array<std::string_view, 13> kKeys{"os",  "arch",    "config", "toolchain", "windows", "linux", "macos",
                                                 "ios", "android", "apple",  "wasm",      "unix",    "debug_assertions"};
constexpr std::array<std::string_view, 3> kFutureKeys{"env", "feature", "compiler_version"};
// Keys that are boolean flags (no `= "value"`).
constexpr std::array<std::string_view, 9> kFlagKeys{"windows", "linux", "macos", "ios", "android", "apple", "wasm", "unix", "debug_assertions"};

bool contains(auto& arr, std::string_view k) {
    for (auto x : arr)
        if (!x.empty() && x == k) return true;
    return false;
}

class CfgParser {
public:
    CfgParser(std::string_view text, const diag::SourceLoc& base) : s_(text), base_(base) {}

    diag::Result<CfgExpr> run() {
        auto e = expr(0);
        if (!e) return e;
        skipWs();
        if (pos_ != s_.size()) return err("E0401", "unexpected text after the expression");
        return e;
    }

private:
    diag::Unexpected err(std::string code, std::string msg, std::size_t at = std::string_view::npos,
                         std::size_t len = 1) {
        if (at == std::string_view::npos) at = pos_;
        diag::Error e = diag::makeError(std::move(code), std::format("invalid cfg expression: {}", msg));
        diag::SourceLoc l = base_;
        if (l.valid()) {
            l.col += static_cast<std::uint32_t>(at);
            l.length = static_cast<std::uint32_t>(len == 0 ? 1 : len);
            e.loc = l;
        }
        e.notes.push_back(std::format("in '{}'", s_));
        if (e.code == "E0401") e.help.push_back("expected all(...), any(...), not(...), or a key such as windows or config = \"release\"");
        return std::unexpected(std::move(e));
    }

    void skipWs() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t')) ++pos_;
    }

    std::string_view ident() {
        skipWs();
        const std::size_t start = pos_;
        while (pos_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '_')) ++pos_;
        return s_.substr(start, pos_ - start);
    }

    diag::Result<CfgExpr> expr(int depth) {
        if (depth > 32) return err("E0401", "nested too deeply");
        skipWs();
        const std::size_t start = pos_;
        const std::string_view id = ident();
        if (id.empty()) return err("E0401", pos_ < s_.size() ? std::format("unexpected '{}'", s_[pos_]) : "unexpected end");
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '(') {
            CfgExpr e;
            if (id == "all") e.kind = CfgExpr::Kind::All;
            else if (id == "any") e.kind = CfgExpr::Kind::Any;
            else if (id == "not") e.kind = CfgExpr::Kind::Not;
            else return err("E0401", std::format("unknown function '{}'", id), start, id.size());
            ++pos_;
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == ')') {
                ++pos_;
                if (e.kind == CfgExpr::Kind::Not) return err("E0401", "not() needs exactly one argument", start);
                return e;
            }
            while (true) {
                auto child = expr(depth + 1);
                if (!child) return child;
                e.children.push_back(std::move(*child));
                skipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == ')') {
                    ++pos_;
                    break;
                }
                return err("E0401", "expected ',' or ')'");
            }
            if (e.kind == CfgExpr::Kind::Not && e.children.size() != 1)
                return err("E0401", "not() needs exactly one argument", start, id.size());
            return e;
        }
        // A predicate.
        if (contains(kFutureKeys, id))
            return err("E0004", std::format("cfg key '{}' is part of the format but not implemented yet", id), start, id.size());
        if (!contains(kKeys, id)) {
            auto e = err("E0402", std::format("unknown cfg key '{}'", id), start, id.size());
            e.error().help.clear();
            if (auto d = diag::didYouMean(id, std::vector<std::string>(kKeys.begin(), kKeys.end())))
                e.error().help.push_back(std::format("did you mean '{}'?", *d));
            e.error().help.push_back("known keys: os, arch, config, toolchain, windows, linux, macos, ios, android, apple, wasm, unix, debug_assertions");
            return e;
        }
        CfgExpr e;
        e.key = std::string(id);
        if (pos_ < s_.size() && s_[pos_] == '=') {
            ++pos_;
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != '"') return err("E0401", "expected a quoted string after '='");
            const std::size_t q = s_.find('"', pos_ + 1);
            if (q == std::string_view::npos) return err("E0401", "unterminated string");
            e.kind = CfgExpr::Kind::Equals;
            e.value = std::string(s_.substr(pos_ + 1, q - pos_ - 1));
            pos_ = q + 1;
            if (contains(kFlagKeys, e.key))
                return err("E0401", std::format("'{}' is a flag and takes no value", e.key), start, id.size());
            return e;
        }
        if (!contains(kFlagKeys, e.key))
            return err("E0401", std::format("'{}' needs a value, e.g. {} = \"...\"", e.key, e.key), start, id.size());
        e.kind = CfgExpr::Kind::Flag;
        return e;
    }

    std::string_view s_;
    diag::SourceLoc base_;
    std::size_t pos_ = 0;
};

}  // namespace

bool isKnownCfgKey(std::string_view key) noexcept { return contains(kKeys, key); }

diag::Result<CfgExpr> parseCfg(std::string_view text, const diag::SourceLoc& base) {
    return CfgParser(text, base).run();
}

bool evalCfg(const CfgExpr& e, const CfgContext& ctx) {
    switch (e.kind) {
        case CfgExpr::Kind::All:
            for (const auto& c : e.children)
                if (!evalCfg(c, ctx)) return false;
            return true;
        case CfgExpr::Kind::Any:
            for (const auto& c : e.children)
                if (evalCfg(c, ctx)) return true;
            return false;
        case CfgExpr::Kind::Not: return !evalCfg(e.children.at(0), ctx);
        case CfgExpr::Kind::Flag:
            if (e.key == "apple") return ctx.os == "macos" || ctx.os == "ios" || ctx.os == "tvos" || ctx.os == "watchos" || ctx.os == "visionos";
            if (e.key == "wasm") return ctx.arch == "wasm32" || ctx.arch == "wasm64";
            if (e.key == "unix") return !ctx.os.empty() && ctx.os != "windows" && ctx.os != "wasi" && ctx.os != "none";
            if (e.key == "debug_assertions") return ctx.debugAssertions;
            return ctx.os == e.key;
        case CfgExpr::Kind::Equals:
            if (e.key == "os") return ctx.os == e.value;
            if (e.key == "arch") return ctx.arch == e.value;
            if (e.key == "config") return ctx.config == e.value;
            if (e.key == "toolchain") return ctx.toolchain == e.value;
            return false;
    }
    return false;
}

std::string toString(const CfgExpr& e) {
    switch (e.kind) {
        case CfgExpr::Kind::Flag: return e.key;
        case CfgExpr::Kind::Equals: return std::format("{} = \"{}\"", e.key, e.value);
        default: break;
    }
    std::string s = e.kind == CfgExpr::Kind::All ? "all(" : e.kind == CfgExpr::Kind::Any ? "any(" : "not(";
    for (std::size_t i = 0; i < e.children.size(); ++i) {
        if (i) s += ", ";
        s += toString(e.children[i]);
    }
    return s + ")";
}

}  // namespace cmakeplus::manifest
