#include <windhover/model/project_pch.hpp>

#include "scan_cache.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/model/std_headers.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <deque>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace windhover::model {

namespace tc = toolchain;

// ---------------------------------------------------------------- the scanner

namespace {

bool identStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool digit(char c) { return c >= '0' && c <= '9'; }
bool identChar(char c) { return identStart(c) || digit(c); }
bool blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

std::string_view identAt(std::string_view s) {
    if (s.empty() || !identStart(s.front())) return {};
    std::size_t n = 1;
    while (n < s.size() && identChar(s[n])) ++n;
    return s.substr(0, n);
}

// Whether a macro of the platform or compiler is defined; nullopt: not known here.
// `asked`: gets the macro if the answer depends on what the project defines.
std::optional<bool> knownMacro(std::string_view name, const ScanTarget& t, std::vector<std::uint64_t>* asked) {
    if (name == "__cplusplus") return true;
    // Tools that read headers and are not the compiler, and targets Windhover does not build for.
    for (const auto n : {"SWIG", "RC_INVOKED", "Q_MOC_RUN", "DOXYGEN_SHOULD_SKIP_THIS", "__CUDACC__", "__CYGWIN__", "__sun"})
        if (name == n) return false;
    for (const auto& [macro, os] : {std::pair{"__EMSCRIPTEN__", "emscripten"}, std::pair{"__ANDROID__", "android"}, std::pair{"__FreeBSD__", "freebsd"},
                                    std::pair{"__OpenBSD__", "openbsd"}, std::pair{"__NetBSD__", "netbsd"}})
        if (name == macro) return t.os == os;
    if (name == "__MINGW32__" || (name == "__MINGW64__" && t.arch != "x86")) return t.windows && !t.msvc;
    if (name == "_WIN32") return t.windows;
    if (name == "_MSC_VER") return t.msvc;
    for (const auto n : {"WIN32", "_WIN64", "WIN64", "_WINDOWS", "OS_WIN"})
        if (name == n && !t.windows) return false;
    if (name == "_WIN64" && (t.arch == "x64" || t.arch == "arm64")) return true;
    for (const auto n : {"__ARM_NEON", "__ARM_NEON__", "__ARM_FEATURE_SVE", "__aarch64__", "__arm__", "_M_ARM", "_M_ARM64", "_M_ARM64EC"})
        if (name == n && (t.arch == "x64" || t.arch == "x86")) return false;
    for (const auto n : {"__x86_64__", "__i386__", "_M_X64", "_M_IX86", "__SSE2__"})
        if (name == n && t.arch == "arm64") return false;
    if (name == "__APPLE__") return t.apple;
    if (name == "__linux__") return !t.windows && !t.apple && (t.os.empty() || t.os == "linux" || t.os == "android");
    if (name == "__clang__") return t.clang;
    if (name == "__GNUC__") return !t.msvc;
    if (name == "_DEBUG" && t.windows) return t.debugRuntime;
    if (asked) asked->push_back(macroId(name));
    if (t.defined && t.defined->contains(macroId(name))) return true;
    const bool ours = !name.starts_with('_') && name != "linux" && name != "unix" && name != "WIN32" && name != "WIN64";
    static constexpr std::array<std::string_view, 15> kExtensions{
        "__AVX__", "__AVX2__", "__AVX512F__", "__SSE3__", "__SSSE3__", "__SSE4_1__", "__SSE4_2__", "__PCLMUL__",
        "__POPCNT__", "__BMI__", "__BMI2__", "__FMA__", "__F16C__", "__AES__", "__LZCNT__"};
    // <winnt.h> reads it for a memcpy of its own; only a project sets it.
    if (name == "_DBG_MEMCPY_INLINE_" && t.macros) return t.macros->contains(macroId(name)) ? std::nullopt : std::optional(false);
    if (t.macros && (ours || (t.baseline && std::ranges::find(kExtensions, name) != kExtensions.end())) && !t.macros->contains(macroId(name))) return false;
    return std::nullopt;
}

// The value of an #if expression as far as knownMacro() decides it. Anything
// else in it makes the part it belongs to unknown.
class Condition {
public:
    using Value = std::optional<long long>;
    Condition(std::string_view text, const ScanTarget& t, std::vector<std::uint64_t>* asked) : s_(text), t_(t), asked_(asked) {}
    std::optional<bool> eval() {
        const Value v = orExpr();
        skip();
        if (!s_.empty() || failed_ || !v) return std::nullopt;
        return *v != 0;
    }

private:
    void skip() {
        while (!s_.empty() && (blank(s_.front()) || s_.front() == '\\' || s_.front() == '\n')) s_.remove_prefix(1);
    }
    bool take(std::string_view op) {
        skip();
        if (!s_.starts_with(op)) return false;
        s_.remove_prefix(op.size());
        return true;
    }
    Value orExpr() {
        Value v = andExpr();
        while (take("||")) {
            const Value w = andExpr();
            if ((v && *v) || (w && *w)) v = 1;
            else if (!v || !w) v.reset();
            else v = 0;
        }
        return v;
    }
    Value andExpr() {
        Value v = comparison();
        while (take("&&")) {
            const Value w = comparison();
            if ((v && !*v) || (w && !*w)) v = 0;
            else if (!v || !w) v.reset();
            else v = 1;
        }
        return v;
    }
    Value comparison() {
        Value v = unary();
        for (;;) {
            std::string_view op;
            for (const std::string_view o : {"==", "!=", "<=", ">=", "<", ">"})
                if (take(o)) { op = o; break; }
            if (op.empty()) return v;
            const Value w = unary();
            if (!v || !w) v.reset();
            else if (op == "==") v = *v == *w;
            else if (op == "!=") v = *v != *w;
            else if (op == "<=") v = *v <= *w;
            else if (op == ">=") v = *v >= *w;
            else if (op == "<") v = *v < *w;
            else v = *v > *w;
        }
    }
    Value unary() {
        skip();
        if (s_.starts_with("!") && !s_.starts_with("!=")) {
            s_.remove_prefix(1);
            const Value v = unary();
            return v ? Value(*v == 0) : v;
        }
        if (take("(")) {
            const Value v = orExpr();
            if (!take(")")) failed_ = true;
            return v;
        }
        if (const auto name = identAt(s_); !name.empty()) {
            s_.remove_prefix(name.size());
            if (name == "defined") {
                const bool paren = take("(");
                skip();
                const auto of = identAt(s_);
                s_.remove_prefix(of.size());
                if (of.empty() || (paren && !take(")"))) failed_ = true;
                const auto known = knownMacro(of, t_, asked_);
                return known ? Value(*known) : std::nullopt;
            }
            skip();
            if (s_.starts_with("(")) {  // __has_include(<x>), a macro with arguments
                int depth = 0;
                std::size_t n = 0;
                do {
                    if (s_[n] == '(') ++depth;
                    if (s_[n] == ')') --depth;
                    ++n;
                } while (depth > 0 && n < s_.size());
                s_.remove_prefix(n);
                return std::nullopt;
            }
            return knownMacro(name, t_, asked_) == false ? Value(0) : std::nullopt;  // undefined names count as 0
        }
        long long n = 0;
        const auto [end, ec] = std::from_chars(s_.data(), s_.data() + s_.size(), n);
        if (ec != std::errc()) {
            failed_ = true;
            s_ = {};
            return std::nullopt;
        }
        s_.remove_prefix(static_cast<std::size_t>(end - s_.data()));
        while (!s_.empty() && identChar(s_.front())) {  // 201703L; not hexadecimal
            if (s_.front() != 'L' && s_.front() != 'U' && s_.front() != 'l' && s_.front() != 'u') failed_ = true;
            s_.remove_prefix(1);
        }
        return n;
    }

    std::string_view s_;
    const ScanTarget& t_;
    std::vector<std::uint64_t>* asked_;
    bool failed_ = false;
};

// The C++ standard forbids macros of these names (keywords and attributes). Some headers of Microsoft
// define them only to say so, or for C.
bool isKeyword(std::string_view name) {
    static const std::unordered_set<std::string_view> kKeywords{
        "alignas", "alignof", "asm", "auto", "bool", "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class", "concept", "const",
        "consteval", "constexpr", "constinit", "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype", "default", "delete", "do",
        "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "final", "float", "for", "friend", "goto", "if", "inline",
        "int", "long", "mutable", "namespace", "new", "noexcept", "nullptr", "operator", "override", "private", "protected", "public", "register",
        "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static", "static_assert", "static_cast", "struct", "switch", "template",
        "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
        "wchar_t", "while",
        "assume", "carries_dependency", "deprecated", "fallthrough", "likely", "maybe_unused", "no_unique_address", "nodiscard", "noreturn", "unlikely"};
    return kKeywords.contains(name);
}

// When its results change, so must the version in scan_cache.cpp.
class Scanner {
public:
    // Without `identifiers`, HeaderScan::identifiers stays empty. `asked`: see knownMacro().
    Scanner(std::string_view text, const ScanTarget& target, bool identifiers = true, std::vector<std::uint64_t>* asked = nullptr)
        : s_(text), target_(target), identifiers_(identifiers), asked_(asked) {}

    HeaderScan run() {
        bool lineStart = true;
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == '\n') {
                lineStart = true;
                ++i_;
            } else if (blank(c)) {
                ++i_;
            } else if (skipComment()) {
                // still at the start of a line, as far as directives go
            } else if (c == '#' && lineStart) {
                ++i_;
                directive(restOfDirective());
            } else {
                lineStart = false;
                token();
            }
        }
        out_.guarded = out_.guarded || (guard_ == Guard::Closed);
        std::erase_if(out_.identifiers, [&](std::uint64_t m) { return std::ranges::find(undone_, m) != undone_.end(); });
        std::ranges::sort(out_.identifiers);
        const auto dup = std::ranges::unique(out_.identifiers);
        out_.identifiers.erase(dup.begin(), dup.end());
        return std::move(out_);
    }

private:
    enum class Guard : std::uint8_t { None, Maybe, Open, Closed, No };
    // Whether the lines of this branch are read; nullopt: not known.
    struct Frame {
        std::optional<bool> now, outer;
        bool taken = false;    // an earlier branch certainly was
        bool unknown = false;  // an earlier branch may have been
        bool guard = false;
        int depth = 0;         // of braces before it
        std::optional<int> after;  // after the branches so far
    };
    // Each branch of an #if starts at the same depth of braces: often each
    // has its own version of one line that ends with a brace.
    void endBranch(Frame& f) {
        if (f.now != false) f.after = std::max(f.after.value_or(0), depth_);
        depth_ = f.depth;
    }
    std::optional<bool> active() const { return frames_.empty() ? std::optional(true) : frames_.back().now; }
    bool dead() const { return active() == false; }

    bool skipComment() {
        if (s_[i_] != '/' || i_ + 1 >= s_.size()) return false;
        if (s_[i_ + 1] == '/') {
            while (i_ < s_.size() && s_[i_] != '\n') i_ += s_[i_] == '\\' && i_ + 1 < s_.size() ? 2 : 1;
            return true;
        }
        if (s_[i_ + 1] != '*') return false;
        const auto end = s_.find("*/", i_ + 2);
        i_ = end == std::string_view::npos ? s_.size() : end + 2;
        return true;
    }

    // The directive after its '#', with comments and line continuations as spaces.
    std::string restOfDirective() {
        std::string d;
        bool quote = false;
        while (i_ < s_.size() && s_[i_] != '\n') {
            if (s_[i_] == '\\' && (s_.substr(i_ + 1).starts_with("\n") || s_.substr(i_ + 1).starts_with("\r\n"))) {
                i_ += s_[i_ + 1] == '\n' ? 2 : 3;
                d += ' ';
            } else if (!quote && s_[i_] == '/' && skipComment()) {
                d += ' ';
            } else {
                if (s_[i_] == '"') quote = !quote;
                d += s_[i_++];
            }
        }
        return d;
    }

    void read(std::string_view text) {
        for (std::size_t k = 0; k < text.size();) {
            const auto id = identAt(text.substr(k));
            if (id.empty()) {
                // A number's suffix is not an identifier.
                if (digit(text[k])) while (k < text.size() && identChar(text[k])) ++k;
                else ++k;
                continue;
            }
            if (identifiers_) out_.identifiers.push_back(macroId(id));
            k += id.size();
        }
    }

    void directive(const std::string& text) {
        std::string_view d = text;
        const auto trim = [&] {
            while (!d.empty() && blank(d.front())) d.remove_prefix(1);
        };
        trim();
        const std::string_view word = identAt(d);
        d.remove_prefix(word.size());
        trim();
        while (!d.empty() && blank(d.back())) d.remove_suffix(1);
        if (guard_ == Guard::Closed && word != "pragma") guard_ = Guard::No;
        if (guard_ == Guard::Maybe && !(word == "define" && identAt(d) == guardName_)) noGuard();

        if (const auto undefined = undefinesOnly(word, d); !undefined.empty()) {
            directive("undef " + std::string(undefined));
        } else if (word == "if" || word == "ifdef" || word == "ifndef") {
            open(word, d);
        } else if (word == "elif" || word == "else" || word == "elifdef" || word == "elifndef") {
            if (frames_.empty()) return;
            Frame& f = frames_.back();
            if (f.guard) guard_ = Guard::No;
            endBranch(f);
            if (f.now == true) f.taken = true;
            if (!f.now) f.unknown = true;
            std::optional<bool> v = true;
            if (word == "elif") v = Condition(d, target_, asked_).eval();
            else if (word != "else") {
                v = knownMacro(identAt(d), target_, asked_);
                if (v && word == "elifndef") v = !*v;
            }
            if (word != "else" && f.outer != false && !f.taken) read(d);
            f.now = f.taken || f.outer == false ? std::optional(false) : v == false ? v : f.unknown || !f.outer ? std::nullopt : v;
        } else if (word == "endif") {
            if (frames_.empty()) return;
            if (frames_.back().guard && guard_ == Guard::Open) guard_ = Guard::Closed;
            endBranch(frames_.back());
            depth_ = frames_.back().after.value_or(depth_);
            frames_.pop_back();
        } else if (dead()) {
            return;
        } else if (word == "define" || word == "undef") {
            const auto name = identAt(d);
            if (guard_ == Guard::Maybe && word == "define" && name == guardName_) {
                guard_ = Guard::Open;
                return;
            }
            // Undefined before it is used: what it was does not matter, unless a header comes in between.
            if (identifiers_ && word == "undef" && active() == true && std::ranges::find(out_.identifiers, macroId(name)) == out_.identifiers.end())
                undone_.push_back(macroId(name));
            out_.items.push_back({.kind = word == "define" ? HeaderScan::Kind::Define : HeaderScan::Kind::Undef, .sure = active() == true, .name = std::string(name)});
            read(d.substr(name.size()));
        } else if (word == "include" || word == "include_next" || word == "import") {
            HeaderScan::Item it;
            if (!d.empty() && (d.front() == '<' || d.front() == '"'))
                if (const auto end = d.find(d.front() == '<' ? '>' : '"', 1); end != std::string_view::npos) {
                    it.quoted = d.front() == '"';
                    it.name = d.substr(1, end - 1);
                }
            it.nested = depth_ > 0;
            it.sure = active() == true && !it.nested && word == "include";
            if (it.name.empty()) read(d);
            undone_.clear();
            out_.items.push_back(std::move(it));
        } else if (word == "pragma") {
            if (d == "once") out_.guarded = true;
            else if (d.starts_with("pack")) out_.items.push_back({.kind = HeaderScan::Kind::Pack, .name = {}});
        }
    }
    // The first #ifndef of the file was no include guard but a condition.
    void noGuard() {
        guard_ = Guard::No;
        frames_.back().guard = false;
        frames_.back().now = knownMacro(guardName_, target_, asked_);
        if (auto& now = frames_.back().now) now = !*now;
        read(guardName_);
    }

    // #ifdef NAME, #undef NAME, #endif: the same as #undef NAME. Skips the
    // last two lines.
    std::string_view undefinesOnly(std::string_view word, std::string_view d) {
        const auto name = identAt(d);
        if (word != "ifdef" || name.empty() || name.size() != d.size()) return {};
        std::string_view rest = s_.substr(i_);
        for (const std::string_view want : {std::string_view("undef"), std::string_view("endif")}) {
            const auto skip = [&](bool lines) {
                while (!rest.empty() && (blank(rest.front()) || (lines && rest.front() == '\n'))) rest.remove_prefix(1);
            };
            skip(true);
            if (!rest.starts_with('#')) return {};
            rest.remove_prefix(1);
            skip(false);
            if (identAt(rest) != want) return {};
            rest.remove_prefix(want.size());
            skip(false);
            if (want == "endif") break;
            if (identAt(rest) != name) return {};
            rest.remove_prefix(name.size());
        }
        i_ = s_.size() - rest.size();
        return name;
    }

    void open(std::string_view word, std::string_view d) {
        std::optional<bool> v;
        std::string_view guard;
        if (word == "if") {
            v = Condition(d, target_, asked_).eval();
            // #if !defined(NAME)
            std::string_view g = d;
            if (g.starts_with('!')) {
                g.remove_prefix(1);
                while (!g.empty() && (blank(g.front()) || g.front() == '(')) g.remove_prefix(1);
                if (g.starts_with("defined")) {
                    g.remove_prefix(7);
                    while (!g.empty() && (blank(g.front()) || g.front() == '(')) g.remove_prefix(1);
                    guard = identAt(g);
                    g.remove_prefix(guard.size());
                    if (!std::ranges::all_of(g, [](char c) { return blank(c) || c == ')'; })) guard = {};
                }
            }
        } else {
            v = knownMacro(identAt(d), target_, asked_);
            if (v && word == "ifndef") v = !*v;
            if (word == "ifndef") guard = identAt(d);
        }
        Frame f;
        f.outer = active();
        f.depth = depth_;
        if (guard_ == Guard::None && !guard.empty() && frames_.empty()) {
            guard_ = Guard::Maybe;
            guardName_ = guard;
            f.guard = true;
            v = true;
        } else {
            if (guard_ != Guard::Open) guard_ = Guard::No;
            if (f.outer != false) read(d);
        }
        f.now = f.outer == false || v == false ? std::optional(false) : !f.outer ? std::nullopt : v;
        frames_.push_back(f);
    }

    void token() {
        if (guard_ == Guard::Maybe) noGuard();
        if (guard_ == Guard::Closed || guard_ == Guard::None) guard_ = Guard::No;
        const std::size_t from = i_;
        const char c = s_[i_];
        if (identStart(c)) {
            const auto id = identAt(s_.substr(i_));
            i_ += id.size();
            if (i_ < s_.size() && s_[i_] == '"' && id.ends_with('R') && id.size() <= 3) {
                const auto open = s_.find('(', i_);
                if (open != std::string_view::npos) {
                    const std::string close = ")" + std::string(s_.substr(i_ + 1, open - i_ - 1)) + "\"";
                    const auto end = s_.find(close, open);
                    i_ = end == std::string_view::npos ? s_.size() : end + close.size();
                }
            } else if (identifiers_ && !dead()) {
                out_.identifiers.push_back(macroId(id));
            }
        } else if (digit(c)) {
            while (i_ < s_.size() && (identChar(s_[i_]) || s_[i_] == '.' || (s_[i_] == '\'' && i_ + 1 < s_.size() && identChar(s_[i_ + 1])))) ++i_;
        } else if (c == '"' || c == '\'') {
            ++i_;
            while (i_ < s_.size() && s_[i_] != c && s_[i_] != '\n') i_ += s_[i_] == '\\' && i_ + 1 < s_.size() ? 2 : 1;
            if (i_ < s_.size() && s_[i_] == c) ++i_;
        } else {
            if (!dead()) {
                if (c == '{') ++depth_;
                if (c == '}' && depth_ > 0) --depth_;
            }
            ++i_;
        }
        if (!dead()) out_.codeBytes += i_ - from;
    }

    std::string_view s_;
    const ScanTarget& target_;
    bool identifiers_;
    std::vector<std::uint64_t>* asked_;
    std::size_t i_ = 0;
    HeaderScan out_;
    std::vector<Frame> frames_;
    int depth_ = 0;
    Guard guard_ = Guard::None;
    std::string guardName_;
    std::vector<std::uint64_t> undone_;  // macros
};

}  // namespace

std::uint64_t macroId(std::string_view name) noexcept {
    std::uint64_t h = 14695981039346656037ull;
    for (const char c : name) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return h;
}

HeaderScan scanHeader(std::string_view text, const ScanTarget& target) { return Scanner(text, target).run(); }

ScanTarget scanTargetOf(const tc::Toolchain& tc, std::optional<bool> debugRuntime) {
    ScanTarget t;
    t.debugRuntime = debugRuntime;
    t.msvc = tc.family() == tc::Family::Msvc || tc.family() == tc::Family::ClangCl;
    t.clang = tc.family() == tc::Family::Clang || tc.family() == tc::Family::ClangCl;
    const auto info = tc.packageBuildInfo();
    const auto platform = tc.platform();
    t.os = platform.os;
    t.windows = platform.os == "windows";
    t.apple = platform.apple();
    t.arch = info.arch;
    return t;
}

std::string scanFingerprint(const HeaderScan& scan) {
    std::string text;
    for (const auto& it : scan.items)
        text += std::format("{}{}{}{}{}\n", static_cast<int>(it.kind), it.quoted ? 'q' : '-', it.sure ? 's' : '-', it.nested ? 'n' : '-', it.name);
    text += scan.guarded ? "g" : "-";
    return fp::hashBytes(text).hexPrefix(16);
}

// ---------------------------------------------------------------- shared with the planner

tc::CompileOptions stdPchOptions(const tc::CompileOptions& c) {
    tc::CompileOptions o = c;
    o.language = tc::Language::Cxx;
    o.includes.clear();
    // A standard library reads only reserved names (_X, __x), NDEBUG and
    // (Windows C runtime) WINAPI_FAMILY.
    std::erase_if(o.defines, [](const std::string& d) {
        const std::string_view name = std::string_view(d).substr(0, d.find('='));
        return !(name.starts_with('_') || name == "NDEBUG" || name.starts_with("WINAPI_FAMILY"));
    });
    o.pch.reset();
    o.modules.reset();
    return o;
}

namespace {
bool isRegularFile(const std::string& p) {
    const auto st = platform::statFile(platform::fromUtf8(p));
    return st.exists && !st.isDirectory;
}
}  // namespace

bool shadowsStdHeader(const tc::CompileOptions& c, const std::vector<std::string>& headers) {
    for (const auto& dir : c.includes)
        for (const auto& h : headers)
            if (isRegularFile(fp::joinPath(dir.path, h))) return true;
    return false;
}

// ---------------------------------------------------------------- the state file

std::string ProjectPchState::serialize() const {
    std::string o = "windhover-project-pch 2\n";
    for (const auto& g : groups) {
        o += "G\t" + g.key + "\n";
        for (const auto& r : g.roots) o += "R\t" + r + "\n";
        for (const auto& s : g.sources) o += "S\t" + s + "\n";
        if (g.base) o += std::format("B\t{}\n", *g.base);
    }
    for (const auto& [key, n] : decided) o += std::format("K\t{}\t{}\n", key, n);
    for (const auto& [t, headers] : stdHeaders) {
        o += "T\t" + t;
        for (const auto& h : headers) o += "\t" + h;
        o += "\n";
    }
    for (const auto& [f, hash] : files) o += std::format("F\t{}\t{}\n", hash, f);
    return o + "END\n";
}

ProjectPchState ProjectPchState::parse(std::string_view text) {
    ProjectPchState st;
    if (!text.starts_with("windhover-project-pch 2\n") || !text.ends_with("\nEND\n")) return st;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        const std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (line.size() < 2 || line[1] != '\t') continue;
        std::vector<std::string> cols;
        for (std::string_view rest = line.substr(2);;) {
            const auto t = rest.find('\t');
            cols.emplace_back(rest.substr(0, t));
            if (t == std::string_view::npos) break;
            rest.remove_prefix(t + 1);
        }
        const auto number = [](const std::string& c) -> std::optional<std::size_t> {
            std::size_t n = 0;
            return std::from_chars(c.data(), c.data() + c.size(), n).ec == std::errc() ? std::optional(n) : std::nullopt;
        };
        switch (line[0]) {
            case 'G': st.groups.push_back({.key = cols[0], .roots = {}, .sources = {}}); break;
            case 'R': if (!st.groups.empty()) st.groups.back().roots.push_back(cols[0]); break;
            case 'S': if (!st.groups.empty()) st.groups.back().sources.insert(cols[0]); break;
            case 'B':
                if (const auto n = number(cols[0]); n && *n + 1 < st.groups.size() && st.groups[*n].key == st.groups.back().key)
                    st.groups.back().base = n;
                break;
            case 'K':
                if (const auto n = cols.size() == 2 ? number(cols[1]) : std::nullopt) st.decided[cols[0]] = *n;
                break;
            case 'T': st.stdHeaders[cols[0]] = {cols.begin() + 1, cols.end()}; break;
            case 'F': if (cols.size() == 2) st.files[cols[1]] = cols[0]; break;
            default: break;
        }
    }
    return st;
}

// ---------------------------------------------------------------- the choice

namespace {

// In bytes of code, which the compiler reads at about 1 MB per second and core
// (measured with Clang 23 on rocksdb and protobuf, debug).
constexpr double kPchBase = 500'000;    // the standard headers in every precompiled header
constexpr double kPchFactor = 2.0;      // writing it costs about as much as reading the headers
// GCC takes three times as long to write one as to read the headers in it: 2.5 s for the standard
// headers, 1.2 to 3.6 s for 60 to 350 KB of Arrow's own.
constexpr double kPchBaseGcc = 1'300'000;
constexpr double kPchFactorGcc = 4.0;
constexpr double kMinGain = 1'000'000;  // the sources wait for it, so it has to save clearly more
// Declarations of functions and constants, and everything a system header may
// include: compilers get through them much faster.
constexpr double kSystemShare = 0.1;
// Where one can add to another (Naming::pchExtends), only its new headers cost anything. A lower
// minimum made abseil and re2 no faster, a higher one slower.
constexpr double kPchStart = 60'000;
constexpr double kMinGainExtending = 60'000;
// What a source loses with MSVC when it uses one instead of the standard headers' alone, which it
// has to load beside Microsoft's large headers: with ones that save less, abseil and protobuf built
// 1 to 4% slower than without them.
constexpr double kUseCostWindows = 200'000;
constexpr std::size_t kNone = static_cast<std::size_t>(-1);

using FileId = std::uint32_t;
constexpr std::size_t kMaxEntries = 20'000;  // of a walk, for files that include each other again and again
constexpr std::uint64_t kUnseen = 0;  // stands for macros nobody can list, see Chooser::unseen()
using Bits = std::vector<std::uint64_t>;

bool has(const std::vector<std::uint64_t>& sorted, std::uint64_t id) { return std::ranges::binary_search(sorted, id); }

// The files that a source, or a precompiled header, reads: in order.
struct Walk {
    static constexpr std::size_t kNone = ~std::size_t{0}, kDeep = kNone - 1;
    struct Entry {
        FileId file;
        int enter = 0, leave = 0;
        bool nested = false;
        std::size_t parent = kNone;  // index of the file that includes it
    };
    struct MacroEvent {
        std::uint64_t macro;
        FileId file;
        int time;
        bool undef;
        // kNone: certainly happens. Else: when this entry is read, or kDeep: on
        // its own condition.
        std::size_t branch;
        std::size_t entry;  // of `file`, in files
        FileId owner;       // the file, or the one that includes it if it has no include guard
    };
    std::vector<Entry> files;  // those without an include guard each time
    std::vector<std::uint32_t> at;  // by FileId: 1 + index in files; 0: not read
    std::vector<MacroEvent> events;
    std::unordered_map<std::uint64_t, std::vector<MacroEvent>> byMacro;  // `events` but kUnseen, those that matter
    std::vector<const std::string*> missing;  // names of headers that no include folder of the project has (system headers)
    // Set by Chooser::walkOf(): the macros they may read or change, sorted; nullopt: cannot be told.
    std::optional<std::vector<std::uint64_t>> missingMacros;
    [[nodiscard]] bool reads(FileId f) const { return f < at.size() && at[f] != 0; }
    [[nodiscard]] const Entry* find(FileId f) const { return reads(f) ? &files[at[f] - 1] : nullptr; }
    // Adds it as the next of `files`; false: it is there.
    bool enter(FileId f) {
        if (reads(f)) return false;
        if (f >= at.size()) at.resize(f + 1);
        at[f] = static_cast<std::uint32_t>(files.size() + 1);
        return true;
    }
};

// Of a source file with some include folders: the same for all targets that have both.
struct Visit {
    Walk walk;
    std::map<FileId, int> unseenAt;  // the first time each file may define macros that cannot be told
    std::vector<FileId> sure;   // sorted: headers it always includes
};

struct Source {
    std::size_t target, index;  // in the model
    FileId file;
    std::size_t dirs;           // include folders, see Chooser::dirs_
    const Visit* visit = nullptr;
};

struct Candidate {
    std::vector<FileId> roots;
    double weight = 0;
    // Of `roots`, read on their own with the include folders of a source.
    std::map<std::size_t, Walk> walks;
    std::vector<std::uint64_t> reads;  // the macros that appear in them, sorted
};

class Chooser {
public:
    Chooser(ProjectModel& pm, const tc::Toolchain& tc, const std::set<std::string>& unsafe, ProjectPchState& state,
            const std::filesystem::path& scanCache)
        : pm_(pm), tc_(tc), unsafe_(unsafe), state_(state), target_(scanTargetOf(tc)),
          systemDirs_(target_.windows ? tc.systemIncludeDirs() : std::vector<std::string>()),
          unixDirs_(target_.windows ? std::vector<std::string>() : tc.systemIncludeDirs()) {
        if (scanCache.empty() || !target_.windows || systemDirs_.empty()) return;
        std::string key = std::format("{} {} {}", target_.msvc, target_.clang, target_.arch);
        for (const auto& d : systemDirs_) key += "\n" + d;
        cache_.emplace(scanCache / (fp::hashBytes(key).hexPrefix(16) + ".bin"));
        systemIdentifiers_ = true;  // kept, they cost less than a second look
    }

    void run() {
        auto last = std::chrono::steady_clock::now();
        const auto lap = [&](const char* what) {
            const auto now = std::chrono::steady_clock::now();
            diag::debug("time: project PCHs, {}: {} us", what, std::chrono::duration_cast<std::chrono::microseconds>(now - std::exchange(last, now)).count());
        };
        collect();
        lap("read files");
        findReads();
        lap("macros");
        walkSources();
        lap("walk sources");
        ProjectPchState next;
        for (auto& [key, sources] : byKey_) decide(key, sources, next);
        lap("choose");
        for (const auto& t : pm_.targets)
            if (const auto it = state_.stdHeaders.find(t.name); it != state_.stdHeaders.end()) next.stdHeaders.insert(*it);
        for (FileId f = 0; f < paths_.size(); ++f)
            if (scans_[f] && !isSystem(f)) next.files[paths_[f]] = fingerprints_.contains(paths_[f]) ? fingerprints_.at(paths_[f]) : scanFingerprint(*scans_[f]);
        state_ = std::move(next);
    }

private:
    // ---- files
    FileId idOf(const std::string& path) {
        const auto [it, isNew] = ids_.try_emplace(path, static_cast<FileId>(paths_.size()));
        if (isNew) {
            paths_.push_back(path);
            scans_.emplace_back();
        }
        return it->second;
    }
    const HeaderScan& scan(FileId f) {
        if (!scans_[f]) {
            auto text = platform::readFile(platform::fromUtf8(paths_[f]));
            scans_[f] = std::make_unique<HeaderScan>(scanHeader(text ? *text : std::string(), target_));
        }
        return *scans_[f];
    }
    bool exists(const std::string& p) {
        const auto [it, isNew] = isFile_.try_emplace(p, false);
        if (isNew) it->second = isRegularFile(p) || generated_.contains(p);  // not made yet: read as empty
        return it->second;
    }
    std::optional<FileId> resolve(FileId from, const HeaderScan::Item& inc, std::size_t dirs) {
        if (inc.name.empty()) return std::nullopt;
        const auto [it, isNew] = resolved_[dirs].try_emplace(std::pair(inc.quoted ? dirOf(paths_[from]) : std::string(), inc.name));
        if (!isNew) return it->second;
        if (inc.quoted)
            if (auto p = fp::joinPath(it->first.first, inc.name); exists(p)) return it->second = idOf(p);
        for (const auto& d : dirs_[dirs])
            if (auto p = fp::joinPath(d.path, inc.name); exists(p)) return it->second = idOf(p);
        return std::nullopt;
    }
    static std::string dirOf(const std::string& p) { return p.substr(0, p.find_last_of('/')); }

    // ---- system headers (Windows)
    // <windows.h> and what comes with it define thousands of macros, and which
    // of its files are read depends on more of them. So a system header counts
    // as one file named "<windows.h>", that reads and defines whatever any file
    // does that it could include.
    // shortcut: a system header elsewhere counts as harmless; scan those too
    // when one is not.
    struct SystemFile {
        HeaderScan scan;
        std::vector<std::uint64_t> defines, macros;  // sorted; `macros`: also those it undefines
        struct Includes {
            std::vector<const std::string*> files;  // that it may include: keys of systemTargets_
            std::vector<std::string> names;         // looked up in the include folders
            bool computed;                          // one is a macro. No `= false` here: a nested
                                                    // class with a default member initializer is not
                                                    // default-constructible until the enclosing class is
                                                    // complete, which breaks optional::emplace(). emplace()
                                                    // value-initializes it, so it starts false.
        };
        std::optional<Includes> includes;  // see includesOf()
    };
    struct SystemHeader {
        std::set<std::string> files;
        std::set<std::string> names;           // looked up in the include folders
        std::vector<std::uint64_t> macros;     // defined or undefined, sorted
        bool known = false;                    // found, with everything it includes
    };
    static bool isSystemName(const std::string& path) { return path.starts_with('<'); }
    [[nodiscard]] bool isSystem(FileId f) const { return isSystemName(paths_[f]); }
    std::vector<std::string> findSystem(const std::string& name) {
        std::vector<std::string> found;
        for (const auto& d : systemDirs_)
            if (auto p = fp::joinPath(d, name); exists(p)) {
                found.push_back(std::move(p));
                if (!d.contains("/lib/clang/")) break;  // Clang's own go on to Microsoft's of the same name
            }
        return found;
    }
    // Opening a file is slow on Windows, so each is read once, and several at a time.
    std::vector<HeaderScan> scanSystemFiles(const std::vector<std::string>& paths, bool identifiers) {
        std::vector<std::optional<std::string>*> texts;
        for (const auto& p : paths) texts.push_back(&systemTexts_[p]);
        // What a scan depends on besides the text and the name of the cache.
        const auto mode = static_cast<std::uint8_t>((identifiers ? 1 : 0) | (target_.baseline ? 2 : 0) | (target_.debugRuntime ? 4 : 0) |
                                                    (target_.debugRuntime == true ? 8 : 0));
        const auto answer = [this](std::uint64_t m) {
            return static_cast<std::uint8_t>((target_.defined && target_.defined->contains(m) ? 1 : 0) |
                                             (!target_.macros ? 4 : target_.macros->contains(m) ? 2 : 0));
        };
        std::vector<HeaderScan> scans(paths.size());
        std::vector<std::string> fresh(cache_ ? paths.size() : 0);
        std::atomic<std::size_t> next = 0;  // some are a hundred times larger than others
        platform::forEachRange(paths.size(), [&](std::size_t, std::size_t) {
            for (std::size_t k = 0; (k = next++) < paths.size();) {
                const auto path = platform::fromUtf8(paths[k]);
                const auto st = cache_ ? platform::statFile(path) : platform::FileStat{};
                if (cache_)
                    if (auto known = cache_->find(paths[k], st, mode, answer)) {
                        scans[k] = std::move(*known);
                        continue;
                    }
                auto& text = *texts[k];
                if (!text) text = platform::readFile(path).value_or(std::string());
                ScanCache::Asked asked{mode};
                scans[k] = Scanner(*text, target_, identifiers, &asked.macros).run();
                std::erase_if(scans[k].items, [](const auto& i) { return i.kind != HeaderScan::Kind::Include && isKeyword(i.name); });
                sortUnique(asked.macros);
                if (st.exists) fresh[k] = ScanCache::encode(st, asked, answer, scans[k]);
            }
        }, 2);
        for (std::size_t k = 0; k < fresh.size(); ++k)
            if (!fresh[k].empty()) cache_->put(paths[k], mode, std::move(fresh[k]));
        return scans;
    }
    void readSystemFiles(std::vector<std::string> paths) {
        sortUnique(paths);
        std::erase_if(paths, [&](const auto& p) { return systemFiles_.contains(p); });
        auto scans = scanSystemFiles(paths, systemIdentifiers_);
        std::vector<SystemFile> read(paths.size());
        platform::forEachRange(paths.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t k = from; k < to; ++k) {
                auto& f = read[k];
                f.scan = std::move(scans[k]);
                for (const auto& i : f.scan.items)
                    if (i.kind == HeaderScan::Kind::Define || i.kind == HeaderScan::Kind::Undef)
                        (i.kind == HeaderScan::Kind::Define ? f.defines : f.macros).push_back(macroId(i.name));
                sortUnique(f.defines);
                f.macros.insert(f.macros.end(), f.defines.begin(), f.defines.end());
                sortUnique(f.macros);
            }
        }, 4);
        for (std::size_t k = 0; k < paths.size(); ++k) {
            const auto& [path, f] = *systemFiles_.emplace(paths[k], std::move(read[k])).first;
            for (const auto m : f.defines) systemDefiners_[m].push_back(&path);
        }
    }
    // Reads them again with what is known then: with NOMINMAX, <windows.h>
    // defines no min and max, and no memcpy without an option for that. The
    // identifiers count only now.
    void readSystemFilesAgain(ScanTarget target) {
        std::vector<std::string> paths, names;
        for (const auto& [path, f] : systemFiles_) paths.push_back(path);
        for (const auto& [f, h] : systemHeaders_) names.push_back(paths_[f].substr(1, paths_[f].size() - 2));
        systemFiles_.clear();
        systemDefiners_.clear();
        systemHeaders_.clear();
        std::swap(target_, target);
        systemIdentifiers_ = true;
        readSystemFiles(std::move(paths));
        for (const auto& n : names) systemHeader(n);
        std::swap(target_, target);
    }
    template <class T>
    static void sortUnique(std::vector<T>& v) {
        std::ranges::sort(v);
        const auto dup = std::ranges::unique(v);
        v.erase(dup.begin(), dup.end());
    }
    static bool skipped(const HeaderScan::Item& it) { return !it.quoted && (isStandardHeader(it.name) || isCHeader(it.name)); }
    const SystemFile::Includes& includesOf(const std::string& path) {
        SystemFile& f = systemFiles_.at(path);
        if (f.includes) return *f.includes;
        auto& out = f.includes.emplace();
        const auto add = [&](std::string p) { out.files.push_back(&*systemTargets_.insert(std::move(p)).first); };
        for (const auto& it : f.scan.items) {
            if (it.kind != HeaderScan::Kind::Include || skipped(it)) continue;
            if (it.name.empty()) out.computed = true;
            if (auto own = fp::joinPath(dirOf(path), it.name); it.quoted && exists(own)) {
                add(std::move(own));
                continue;
            }
            out.names.push_back(it.name);  // not found: under a condition that is false here
            for (auto& p : findSystem(it.name)) add(std::move(p));
        }
        return out;
    }
    // Reads them and all they may include, so that systemHeader() finds them read.
    void readSystemHeaders(const std::set<std::string>& names) {
        std::vector<std::string> todo;
        std::unordered_set<std::string> seen;
        for (const auto& n : names)
            for (auto& p : findSystem(n))
                if (seen.insert(p).second) todo.push_back(std::move(p));
        while (!todo.empty()) {
            readSystemFiles(todo);
            for (const auto& path : std::exchange(todo, {}))
                for (const auto* p : includesOf(path).files)
                    if (seen.insert(*p).second) todo.push_back(*p);
        }
    }
    // Of `name`, which no include folder of the project has.
    FileId systemHeader(const std::string& name) {
        const FileId id = idOf("<" + fp::asciiLower(name) + ">");
        const auto [entry, isNew] = systemHeaders_.try_emplace(id);
        if (!isNew) return id;
        SystemHeader& h = entry->second;
        auto merged = std::make_unique<HeaderScan>();  // finishSystemHeaders() adds the identifiers
        std::vector<std::string> todo = findSystem(name);
        h.known = !todo.empty();
        readSystemHeaders({name});
        if (h.known) merged->guarded = systemFiles_.at(todo.front()).scan.guarded;
        std::size_t bytes = 0;
        while (!todo.empty()) {
            const std::string path = std::move(todo.back());
            todo.pop_back();
            if (!h.files.insert(path).second) continue;
            bytes += systemFiles_.at(path).scan.codeBytes;
            const auto& includes = includesOf(path);
            if (includes.computed) h.known = false;
            h.names.insert(includes.names.begin(), includes.names.end());
            for (const auto* p : includes.files)
                if (!h.files.contains(*p)) todo.push_back(*p);
        }
        merged->codeBytes = static_cast<std::size_t>(static_cast<double>(bytes) * kSystemShare);
        diag::debug("project PCH: {} may read {} files, {} KB of code{}", paths_[id], h.files.size(), bytes / 1000, h.known ? "" : " (not all found)");
        scans_[id] = std::move(merged);
        return id;
    }
    // What each one defines, and which of the macros `used` it reads.
    void finishSystemHeaders(const std::vector<std::uint64_t>& used) {
        std::vector<SystemFile*> files;
        for (auto& [path, f] : systemFiles_) files.push_back(&f);
        platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t k = from; k < to; ++k) std::erase_if(files[k]->scan.identifiers, [&](std::uint64_t m) { return !has(used, m); });
        }, 16);
        std::vector<std::pair<FileId, SystemHeader*>> headers;
        for (auto& [f, h] : systemHeaders_) headers.emplace_back(f, &h);
        platform::forEachRange(headers.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t k = from; k < to; ++k) {
                auto& reads = scans_[headers[k].first]->identifiers;
                auto& macros = headers[k].second->macros;
                for (const auto& path : headers[k].second->files) {
                    const SystemFile& f = systemFiles_.at(path);
                    reads.insert(reads.end(), f.scan.identifiers.begin(), f.scan.identifiers.end());
                    macros.insert(macros.end(), f.macros.begin(), f.macros.end());
                }
                sortUnique(reads);
                sortUnique(macros);
            }
        }, 1);
    }
    // Whether everything it reads is known, also with these include folders
    // of the project, which come first.
    bool isKnown(FileId f, std::size_t dirs) {
        const auto& h = systemHeaders_.at(f);
        if (!h.known) return false;
        const auto [it, isNew] = systemKnown_.try_emplace({f, dirs}, true);
        if (isNew)
            it->second = std::ranges::none_of(dirs_[dirs], [&](const auto& d) {
                return std::ranges::any_of(h.names, [&](const auto& n) { return exists(fp::joinPath(d.path, n)); });
            });
        return it->second;
    }
    // Whether `reader` may read macro `m` otherwise after another system header
    // that defines it: not when both get it from the same, only file.
    bool foreign(std::uint64_t m, const SystemHeader& reader) const {
        const auto& by = systemDefiners_.at(m);
        return by.size() > 1 || !reader.files.contains(*by.front());
    }

    // Reads all files that these may include, with their include folders: those
    // that are one #include further away side by side.
    void discover(std::vector<std::pair<FileId, std::size_t>> todo) {
        std::set<std::string> system;
        std::erase_if(todo, [&](const auto& t) { return !discovered_.insert(t).second; });
        while (!todo.empty()) {
            std::vector<FileId> files;
            for (const auto& [f, dirs] : todo)
                if (!scans_[f]) files.push_back(f);
            sortUnique(files);
            platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
                for (std::size_t k = from; k < to; ++k) scan(files[k]);
            }, 8);
            for (const auto& [f, dirs] : std::exchange(todo, {}))
                for (const auto& it : scan(f).items) {
                    if (it.kind != HeaderScan::Kind::Include || (!it.quoted && isStandardHeader(it.name))) continue;
                    if (const auto h = resolve(f, it, dirs)) {
                        if (discovered_.emplace(*h, dirs).second) todo.emplace_back(*h, dirs);
                    } else if (target_.windows && !isCHeader(it.name) && !it.name.empty()) {
                        system.insert(it.name);
                    }
                }
        }
        readSystemHeaders(system);
        for (const auto& n : system) systemHeader(n);
    }

    void visit(FileId f, std::size_t dirs, bool nested, Walk& w, int& time, std::size_t parent = Walk::kNone, std::size_t branch = Walk::kNone) {
        const std::size_t self = w.files.size();
        if (!w.enter(f)) {
            // Without an include guard it defines its macros again.
            if (scan(f).guarded || scan(f).items.empty() || self > kMaxEntries) return;
            for (std::size_t i = parent; i != Walk::kNone; i = w.files[i].parent)
                if (w.files[i].file == f) return;
        }
        w.files.push_back({f, time++, 0, nested, parent});
        std::size_t owner = self;
        while (!scan(w.files[owner].file).guarded && w.files[owner].parent != Walk::kNone) owner = w.files[owner].parent;
        if (generated_.contains(paths_[f])) unseen(w, f, self, time);
        const auto& leads = leadsOf(f, dirs);
        for (std::size_t k = 0; k < leads.size(); ++k) {
            const auto& step = (*steps_[f])[k];
            const auto& it = *step.item;
            if (it.kind == HeaderScan::Kind::Define || it.kind == HeaderScan::Kind::Undef) {
                w.events.push_back({step.macro, f, time++, it.kind == HeaderScan::Kind::Undef, it.sure ? branch : Walk::kDeep, self, w.files[owner].file});
            } else if (it.kind == HeaderScan::Kind::Include) {
                const Lead& to = leads[k];
                if (to.kind == Lead::Kind::File) visit(to.file, dirs, nested || it.nested, w, time, self, it.sure ? branch : w.files.size());
                if (to.kind == Lead::Kind::Missing) w.missing.push_back(&it.name);
                if (to.kind == Lead::Kind::System) visitSystem(to.file, to.known, nested || it.nested, w, time, self);
            }
        }
        w.files[self].leave = time++;
    }
    void visitSystem(FileId f, bool known, bool nested, Walk& w, int& time, std::size_t parent = Walk::kNone) {
        const std::size_t self = w.files.size();
        if (!w.enter(f)) return;
        const int enter = time++;
        if (!known) unseen(w, f, self, time);
        else if (const auto macros = systemMacros_.find(f); macros != systemMacros_.end())
            for (const auto m : macros->second) w.events.push_back({m, f, enter, false, Walk::kDeep, self, f});
        w.files.push_back({f, enter, time++, nested, parent});
    }
    // `f` may define macros that cannot be told now. As every file could use
    // one, a precompiled header must not move any header past it.
    void unseen(Walk& w, FileId f, std::size_t entry, int& time) { w.events.push_back({kUnseen, f, time++, false, Walk::kDeep, entry, f}); }
    void indexEvents(Walk& w) const {
        for (const auto& e : w.events)
            if (e.macro != kUnseen && (!e.undef || target_.windows || defined_.contains(e.macro))) w.byMacro[e.macro].push_back(e);
    }
    // A header that is nowhere: its #include stands under a condition that is
    // false here, or nothing would compile.
    [[nodiscard]] bool neverRead(FileId f) const { return !systemDirs_.empty() && paths_[f] != "<>" && systemHeaders_.at(f).files.empty(); }
    static bool isCHeader(std::string_view name) { return name.ends_with(".h") && isStandardHeader("c" + std::string(name.substr(0, name.size() - 2))); }
    void sureHeaders(FileId f, std::size_t dirs, std::set<FileId>& out) {
        const auto& leads = leadsOf(f, dirs);
        for (std::size_t k = 0; k < leads.size(); ++k) {
            const auto& it = *(*steps_[f])[k].item;
            if (it.kind != HeaderScan::Kind::Include || !it.sure) continue;
            if (leads[k].kind == Lead::Kind::File) {
                if (out.insert(leads[k].file).second) sureHeaders(leads[k].file, dirs, out);
            } else if (leads[k].kind == Lead::Kind::System && leads[k].known) {
                out.insert(leads[k].file);
            }
        }
    }

    // ---- sources by compile settings
    void collect() {
        for (const auto& t : pm_.targets) generated_.insert(t.genHeaderDeps.begin(), t.genHeaderDeps.end());
        std::set<std::string> files;
        for (const auto& t : pm_.targets)
            if (t.projectPch && t.pch)
                for (const auto& src : t.sources)
                    if (src.language == tc::Language::Cxx && exists(src.path)) files.insert(src.path);
        for (const auto& f : files) idOf(f);
        platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t f = from; f < to; ++f) scan(static_cast<FileId>(f));
        }, 16);
        std::map<std::vector<std::string>, std::size_t> dirIds;
        std::vector<std::pair<FileId, std::size_t>> found;
        for (std::size_t t = 0; t < pm_.targets.size(); ++t) {
            Target& target = pm_.targets[t];
            if (!target.projectPch || !target.pch) continue;
            if (shadowsStdHeader(target.compile, target.pch->stdHeaders)) continue;
            // An option may add folders that are not known here.
            if (std::ranges::any_of(target.compile.extraFlags, [](const std::string& f) {
                    return f.starts_with("-I") || f.starts_with("-i") || f.contains("sysroot") || f.contains("-stdlib") || f.contains("-nostdinc");
                }))
                unixDirs_.clear();
            std::vector<std::string> list;
            for (const auto& d : target.compile.includes) list.push_back(d.path);
            const auto [dir, isNew] = dirIds.try_emplace(list, dirs_.size());
            if (isNew) {
                dirs_.push_back(target.compile.includes);
                resolved_.emplace_back();
                leads_.emplace_back();
            }
            const std::string key = keyOf(target);
            for (std::size_t i = 0; i < target.sources.size(); ++i) {
                const auto& src = target.sources[i];
                if (src.language != tc::Language::Cxx || src.pchExcluded || unsafe_.contains(src.path) || !exists(src.path)) continue;
                Source s{t, i, idOf(src.path), dir->second};
                if (packsBeforeIncludes(scan(s.file))) continue;
                found.emplace_back(s.file, s.dirs);
                byKey_[key].push_back(std::move(s));
            }
        }
        discover(std::move(found));
        for (FileId f = 0; f < paths_.size(); ++f)
            if (scans_[f] && !isSystem(f)) fingerprints_[paths_[f]] = scanFingerprint(*scans_[f]);
        readConditions();
        if (!systemIdentifiers_) readSystemFilesAgain(target_);
        systemTexts_.clear();
        if (cache_) cache_->store();
    }
    // Reads the files again with what is known now that all macros are:
    // <windows.h> often comes behind an #ifdef of an option of the project.
    // Elsewhere only the macros that every target defines are.
    void readConditions() {
        const auto mayBeAnything = [&](FileId f) {
            return generated_.contains(paths_[f]) || (isSystem(f) && !neverRead(f) && !systemHeaders_.at(f).known);
        };
        for (FileId f = 0; f < scans_.size(); ++f)
            if (scans_[f] && mayBeAnything(f)) return;
        if (target_.windows && systemDirs_.empty()) return;
        std::set<std::uint64_t> macros, defined;
        for (const auto& [m, by] : systemDefiners_) macros.insert(m);
        // The C library's; the C++ library defines only reserved names.
        std::vector<std::string> library;
        for (const auto n : {"assert", "ctype", "errno", "fenv", "float", "inttypes", "iso646", "limits", "locale", "math", "setjmp", "signal", "stdarg",
                             "stddef", "stdint", "stdio", "stdlib", "string", "time", "uchar", "wchar", "wctype"})
            for (auto& path : findSystem(std::string(n) + ".h")) library.push_back(std::move(path));
        addMacros(std::move(library), libraryMacros_);
        macros.insert(libraryMacros_.begin(), libraryMacros_.end());
        allKnown_ = target_.windows;
        for (const auto& s : scans_)
            if (s)
                for (const auto& it : s->items)
                    if (it.kind != HeaderScan::Kind::Include && it.kind != HeaderScan::Kind::Pack) macros.insert(macroId(it.name));
        std::map<std::uint64_t, std::size_t> uses;
        std::set<std::size_t> targets;
        for (const auto& [key, sources] : byKey_)
            for (const auto& src : sources) targets.insert(src.target);
        for (const auto t : targets) {
            std::set<std::uint64_t> own;
            for (const auto& d : pm_.targets[t].compile.defines)
                if (allKnown_ || !d.starts_with('_')) own.insert(macroId(std::string_view(d).substr(0, d.find('='))));
            for (const auto m : own) ++uses[m];
        }
        // A #define of one that is defined changes nothing that matters here.
        std::set<std::uint64_t> undefined = libraryMacros_;
        const auto undefines = [&](const HeaderScan& s) {
            for (const auto& it : s.items)
                if (it.kind == HeaderScan::Kind::Undef) undefined.insert(macroId(it.name));
        };
        for (const auto& s : scans_)
            if (s) undefines(*s);
        for (const auto& [path, f] : systemFiles_) undefines(f.scan);
        for (const auto& [m, n] : uses)
            if (n == targets.size() && !undefined.contains(m)) defined.insert(m);
        for (const auto& [m, n] : uses) macros.insert(m);
        ScanTarget target = target_;
        if (allKnown_) target.macros = &macros;
        target.defined = &defined;
        target.baseline = std::ranges::none_of(targets, [&](std::size_t t) {
            return std::ranges::any_of(pm_.targets[t].compile.extraFlags, [](const std::string& f) {
                return f.contains("arch") || f.starts_with("-m") || f.contains(":-m") || f == "-Xclang";
            });
        });
        // An #include of a macro may define anything, unless its own condition
        // is false: then what was assumed here holds.
        const auto computed = [](const HeaderScan& s) {
            return std::ranges::any_of(s.items, [](const auto& i) { return i.kind == HeaderScan::Kind::Include && i.name.empty(); });
        };
        for (std::size_t f = 0; f < scans_.size(); ++f) {
            if (!scans_[f] || isSystem(static_cast<FileId>(f)) || !computed(*scans_[f])) continue;
            const auto text = platform::readFile(platform::fromUtf8(paths_[f]));
            if (text && !computed(scanHeader(*text, target))) continue;
            allKnown_ = false;
            return;
        }
        std::vector<std::unique_ptr<HeaderScan>> again(scans_.size());
        platform::forEachRange(scans_.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t f = from; f < to; ++f)
                if (scans_[f] && !isSystem(static_cast<FileId>(f)) &&
                    (allKnown_ || std::ranges::any_of(defined, [&](std::uint64_t m) { return std::ranges::binary_search(scans_[f]->identifiers, m); })))
                    if (const auto text = platform::readFile(platform::fromUtf8(paths_[f]))) again[f] = std::make_unique<HeaderScan>(scanHeader(*text, target));
        }, 16);
        for (std::size_t f = 0; f < scans_.size(); ++f)
            if (again[f]) scans_[f] = std::move(again[f]);
        if (allKnown_) readSystemFilesAgain(target);
    }
    // Of system files and those they include.
    void addMacros(std::vector<std::string> todo, std::set<std::uint64_t>& out) {
        std::set<std::string> seen;
        while (!todo.empty()) {
            sortUnique(todo);
            std::erase_if(todo, [&](const auto& p) { return !seen.insert(p).second; });
            std::vector<std::string> next;
            for (const auto& scan : scanSystemFiles(todo, false))
                for (const auto& it : scan.items) {
                    if (it.kind == HeaderScan::Kind::Define) out.insert(macroId(it.name));
                    if (it.kind == HeaderScan::Kind::Include)
                        for (auto& q : findSystem(it.name)) next.push_back(std::move(q));
                }
            todo = std::move(next);
        }
    }
    void walkSources() {
        std::vector<std::pair<const std::pair<FileId, std::size_t>, Visit>*> todo;
        for (auto& [key, sources] : byKey_)
            for (auto& s : sources) {
                const auto [it, isNew] = visits_.try_emplace({s.file, s.dirs});
                s.visit = &it->second;
                if (isNew) todo.push_back(&*it);
            }
        const auto walk = [&](std::size_t from, std::size_t to) {
            for (std::size_t k = from; k < to; ++k) {
                const auto [file, dirs] = todo[k]->first;
                Visit v;
                int time = 0;
                visit(file, dirs, false, v.walk, time);
                indexEvents(v.walk);
                for (const auto& e : v.walk.events)
                    if (e.macro == kUnseen) v.unseenAt.try_emplace(e.file, e.time);
                std::set<FileId> sure;
                sureHeaders(file, dirs, sure);
                sure.erase(file);
                v.sure.assign(sure.begin(), sure.end());
                todo[k]->second = std::move(v);
            }
        };
        // Side by side nothing new may be looked up. All of it should be known.
        for (const auto& [f, dirs] : discovered_) leadsOf(f, dirs);
        sideBySide_ = true;
        platform::forEachRange(todo.size(), walk, 8);
        sideBySide_ = false;
        if (missed_) walk(0, todo.size());
    }
    // Of the identifiers in each file, those that are macros anywhere.
    void findReads() {
        std::set<std::uint64_t> names;
        for (const auto& s : scans_)
            if (s)
                for (const auto& it : s->items) {
                    if (it.kind == HeaderScan::Kind::Define) defined_.insert(macroId(it.name));
                    if (it.name.starts_with('_') && it.kind != HeaderScan::Kind::Include) reserved_.insert(macroId(it.name));
                    if (it.kind == HeaderScan::Kind::Define || it.kind == HeaderScan::Kind::Undef) names.insert(macroId(it.name));
                }
        for (const auto& t : pm_.targets)
            for (const auto& d : t.compile.defines) commandLine_.insert(macroId(std::string_view(d).substr(0, d.find('='))));
        names.insert(commandLine_.begin(), commandLine_.end());
        // A state from before may name system headers that no source includes now.
        for (const auto& g : state_.groups)
            for (const auto& root : g.roots)
                if (target_.windows && root.starts_with('<')) systemHeader(root.substr(1, root.size() - 2));
        if (target_.windows) scans_[idOf("<>")] = std::make_unique<HeaderScan>();  // for #include MACRO
        systemDefiners_.erase(macroId("NULL"));  // all the same
        std::vector<std::uint64_t> system;
        for (const auto& [m, by] : systemDefiners_) system.push_back(m);
        std::ranges::sort(system);
        std::vector<std::uint64_t> used = system;
        used.insert(used.end(), names.begin(), names.end());
        sortUnique(used);
        finishSystemHeaders(used);
        std::unordered_set<std::uint64_t> alone = {commandLine_.begin(), commandLine_.end()};
        alone.insert(system.begin(), system.end());
        for (const auto& [f, h] : systemHeaders_) alone.insert(h.macros.begin(), h.macros.end());
        findAlike(alone);
        reads_.resize(scans_.size());
        const auto common = [](const std::vector<std::uint64_t>& few, const auto& many, std::vector<std::uint64_t>& out) {
            if (few.size() * 16 > many.size()) std::ranges::set_intersection(few, many, std::back_inserter(out));
            else std::ranges::copy_if(few, std::back_inserter(out), [&](std::uint64_t m) { return has(many, m); });
        };
        const std::vector<std::uint64_t> known(names.begin(), names.end());
        platform::forEachRange(scans_.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t f = from; f < to; ++f) {
                if (!scans_[f]) continue;
                auto& reads = reads_[f];
                common(scans_[f]->identifiers, known, reads);
                for (auto& m : reads)
                    if (const auto it = alike_.find(m); it != alike_.end()) m = it->second;
                std::vector<std::uint64_t> more;
                common(scans_[f]->identifiers, system, more);
                if (const auto h = systemHeaders_.find(static_cast<FileId>(f)); h != systemHeaders_.end())
                    std::erase_if(more, [&](std::uint64_t m) { return !foreign(m, h->second); });
                reads.insert(reads.end(), more.begin(), more.end());
                reads.push_back(kUnseen);
                sortUnique(reads);
            }
        }, 16);
        for (std::size_t f = 0; f < reads_.size(); ++f)
            for (const auto m : reads_[f]) readersOf_[m].push_back(static_cast<FileId>(f));
        std::map<std::uint64_t, std::vector<FileId>> definers;
        for (const auto& [f, h] : systemHeaders_)
            for (const auto m : h.macros)
                if (!systemDefiners_.contains(m) && !names.contains(m)) continue;  // only undefined, in case
                else if (const auto it = readersOf_.find(m); it != readersOf_.end() && (it->second.size() > 1 || it->second.front() != f))
                    definers[m].push_back(f);
        // There are thousands, but those that the same headers define and the
        // same files read all come to the same: one of them stands for all.
        std::set<std::tuple<std::vector<FileId>, std::vector<FileId>, bool, bool>> seen;
        for (const auto& [m, by] : definers) {
            if (!names.contains(m)) {
                const auto files = systemDefiners_.find(m);
                if (!seen.emplace(by, readersOf_.at(m), files != systemDefiners_.end() && files->second.size() == 1, libraryMacros_.contains(m)).second) continue;
            }
            for (const auto f : by) systemMacros_[f].push_back(m);
        }
    }
    // Macros that the same files define and undefine, between the same includes,
    // always come to the same, such as the hundred of protobuf's port_def.inc:
    // one of them stands for all. Not those in `alone`.
    void findAlike(const std::unordered_set<std::uint64_t>& alone) {
        std::unordered_map<std::uint64_t, std::string> where;
        for (std::size_t f = 0; f < scans_.size(); ++f) {
            if (!scans_[f]) continue;
            std::uint32_t includes = 0;
            for (const auto& it : scans_[f]->items) {
                if (it.kind == HeaderScan::Kind::Include) ++includes;
                if (it.kind != HeaderScan::Kind::Define && it.kind != HeaderScan::Kind::Undef) continue;
                if (const auto m = macroId(it.name); !alone.contains(m))
                    where[m] += std::format("{} {} {}{}\n", f, includes, it.kind == HeaderScan::Kind::Undef ? 'u' : 'd', it.sure ? 's' : '-');
            }
        }
        std::map<std::tuple<std::string_view, bool, bool>, std::uint64_t> first;
        for (const auto& [m, text] : where) {
            const auto [it, isNew] = first.try_emplace({text, reserved_.contains(m), libraryMacros_.contains(m)}, m);
            if (!isNew) alike_[m] = it->second;
        }
    }
    // The includes of a file and the macros it changes, without those that no
    // file reads or that another one stands for.
    struct Step {
        const HeaderScan::Item* item;
        std::uint64_t macro;  // not of an include
    };
    const std::vector<Step>& steps(FileId f) {
        if (f >= steps_.size()) steps_.resize(scans_.size());
        if (!steps_[f]) {
            auto& list = steps_[f].emplace();
            for (const auto& it : scan(f).items) {
                const auto m = it.kind == HeaderScan::Kind::Define || it.kind == HeaderScan::Kind::Undef ? macroId(it.name) : 0;
                if (it.kind == HeaderScan::Kind::Include || (m != 0 && !alike_.contains(m) && readersOf_.contains(m))) list.push_back({&it, m});
            }
        }
        return *steps_[f];
    }
    // Where the #include of a step leads.
    struct Lead {
        // None: to a header of the standard library, which reads only reserved
        // names (stdPchOptions()), or it is never read. Missing: not found.
        enum class Kind : std::uint8_t { None, File, System, Missing };
        Kind kind = Kind::None;
        FileId file = 0;
        bool known = false;  // System: see isKnown()
    };
    // Of each of steps(f), with these include folders.
    const std::vector<Lead>& leadsOf(FileId f, std::size_t dirs) {
        auto& byFile = leads_[dirs];
        if (f < byFile.size() && byFile[f]) return *byFile[f];
        if (sideBySide_) {  // see walkSources()
            static const std::vector<Lead> kNothing;
            missed_ = true;
            return kNothing;
        }
        std::vector<Lead> out;
        for (const auto& step : steps(f)) {
            const auto& it = *step.item;
            auto& to = out.emplace_back();
            if (it.kind != HeaderScan::Kind::Include || (!it.quoted && isStandardHeader(it.name))) continue;
            if (const auto h = resolve(f, it, dirs)) {
                to = {Lead::Kind::File, *h};
            } else if (isCHeader(it.name)) {
                continue;
            } else if (!target_.windows) {
                to.kind = Lead::Kind::Missing;
            } else if (it.name.empty()) {
                to = {Lead::Kind::System, idOf("<>")};
            } else if (const FileId h2 = systemHeader(it.name); !neverRead(h2)) {
                to = {Lead::Kind::System, h2, isKnown(h2, dirs)};
            }
        }
        if (f >= byFile.size()) byFile.resize(scans_.size());
        return byFile[f].emplace(std::move(out));
    }
    static bool packsBeforeIncludes(const HeaderScan& s) {
        const auto pack = std::ranges::find(s.items, HeaderScan::Kind::Pack, &HeaderScan::Item::kind);
        return std::any_of(pack, s.items.end(), [](const auto& it) { return it.kind == HeaderScan::Kind::Include; });
    }
    // The command that compiles a precompiled header for the target, without
    // what usable() compares. The headers wait for the same generated files.
    std::string keyOf(const Target& t) const {
        tc::CompileOptions o = stdPchOptions(t.compile);
        o.timeTrace = false;
        o.pch = tc::PchOptions{tc::PchOptions::Mode::Create, "HDR", "PCH"};
        const std::string root = fp::normalizePath(platform::toUtf8(pm_.root));
        std::string text;
        for (const auto& x : tc_.compile(o, tc::CompileRequest{"HDR", "PCH", "PCH.d"}).argv) text += fp::mapRoot(x, root, "$SRC") + "\n";
        for (const auto& m : t.pch->quietMacros) text += "quiet " + m + "\n";
        for (const auto& h : t.genHeaderDeps) text += "gen " + fp::mapRoot(h, root, "$SRC") + "\n";
        return fp::hashBytes(text).hexPrefix(16);
    }

    // ---- candidates
    Candidate makeCandidate(std::vector<FileId> roots, double weight) {
        Candidate c;
        c.roots = std::move(roots);
        c.weight = weight;
        return c;
    }
    const Walk& walkOf(Candidate& c, std::size_t dirs) {
        const auto [it, isNew] = c.walks.try_emplace(dirs);
        if (isNew) {
            int time = 0;
            for (const auto r : c.roots) isSystem(r) ? visitSystem(r, paths_[r] != "<>" && isKnown(r, dirs), false, it->second, time) : visit(r, dirs, false, it->second, time);
            indexEvents(it->second);
            addMissing(it->second);
            if (c.walks.size() == 1) {
                for (const auto& f : it->second.files) {
                    c.reads.insert(c.reads.end(), reads_[f.file].begin(), reads_[f.file].end());
                }
                std::ranges::sort(c.reads);
                const auto dup = std::ranges::unique(c.reads);
                c.reads.erase(dup.begin(), dup.end());
            }
        }
        return it->second;
    }
    // Elsewhere than on Windows: the macros that a system header, and those it includes, read or change.
    // nullopt: one of them includes a macro. A header that is nowhere stands under a condition that is
    // false here.
    const std::optional<std::vector<std::uint64_t>>& macrosOfMissing(const std::string& name) {
        const auto [entry, isNew] = missing_.try_emplace(name);
        auto& out = entry->second;
        if (!isNew || name.empty() || unixDirs_.empty()) return out;
        std::vector<std::string> todo;
        const auto find = [&](const std::string& n) {
            for (const auto& d : unixDirs_)
                if (auto p = fp::joinPath(d, n); exists(p)) return todo.push_back(std::move(p));
        };
        find(name);
        std::vector<std::uint64_t> macros;
        std::unordered_set<std::string> seen;
        while (!todo.empty()) {
            const std::string path = std::move(todo.back());
            todo.pop_back();
            if (!seen.insert(path).second) continue;
            const auto text = platform::readFile(platform::fromUtf8(path));
            const auto s = scanHeader(text ? *text : std::string(), target_);
            macros.insert(macros.end(), s.identifiers.begin(), s.identifiers.end());
            for (const auto& i : s.items) {
                if (i.kind != HeaderScan::Kind::Include) {
                    macros.push_back(macroId(i.name));
                } else if (i.name.empty()) {
                    return out;
                } else if (auto own = fp::joinPath(dirOf(path), i.name); i.quoted && exists(own)) {
                    todo.push_back(std::move(own));
                } else if (!skipped(i)) {
                    find(i.name);
                }
            }
        }
        sortUnique(macros);
        out = std::move(macros);
        return out;
    }
    void addMissing(Walk& w) {
        w.missingMacros.emplace();
        for (const auto* name : w.missing) {
            const auto& macros = macrosOfMissing(*name);
            if (!macros) return w.missingMacros.reset();
            w.missingMacros->insert(w.missingMacros->end(), macros->begin(), macros->end());
        }
        sortUnique(*w.missingMacros);
    }
    std::vector<std::string> relevantDefines(const Candidate& c, const Walk& w, const Source& s) const {
        std::vector<std::string> out;
        for (const auto& d : pm_.targets[s.target].compile.defines) {
            const std::string name = d.substr(0, d.find('='));
            const auto id = macroId(name.substr(0, name.find('(')));
            // Headers that cannot be read here may read any name but those
            // that CMake and Visual Studio make up for each library.
            const bool exports = name.ends_with("_EXPORTS") || name.ends_with("_EXPORT");
            // -Dprivate=public changes the standard headers too.
            if (isKeyword(name) || has(c.reads, id) || std::ranges::find(w.events, id, &Walk::MacroEvent::macro) != w.events.end() ||
                (w.missingMacros ? has(*w.missingMacros, id) : !exports))
                out.push_back(d);
        }
        return out;
    }

    // What a macro may be after the first `n` of its events, latest first.
    using MacroState = std::vector<std::uint64_t>;
    static constexpr std::uint64_t kUndefined = ~std::uint64_t{0}, kInitial = kUndefined - 1, kFromSystem = kUndefined - 2;
    MacroState stateAfter(std::uint64_t macro, const std::vector<Walk::MacroEvent>& events, std::size_t n, FileId reader) const {
        MacroState out;
        const auto add = [&](std::uint64_t x) {
            if (std::ranges::find(out, x) == out.end()) out.push_back(x);
        };
        while (n > 0) {
            const auto& e = events[--n];
            if (e.file == reader) continue;
            // Several system headers may get it from one file.
            const auto by = isSystem(e.file) ? systemDefiners_.find(macro) : systemDefiners_.end();
            add(e.undef ? kUndefined : by != systemDefiners_.end() && by->second.size() == 1 ? kFromSystem : e.file);
            if (e.branch == Walk::kNone) return out;
            // Either all of the branch happened, and then this was the last of it, or nothing.
            while (e.branch != Walk::kDeep && n > 0 && events[n - 1].entry >= e.branch && (events[n - 1].time < 0) == (e.time < 0)) --n;
        }
        // The compiler or the C library may define others.
        const bool known = !target_.windows || (allKnown_ && !reserved_.contains(macro) && !libraryMacros_.contains(macro));
        add(known && !commandLine_.contains(macro) ? kUndefined : kInitial);
        return out;
    }
    // What the file `reader` sees of the macro: its state before and after each
    // include that changes it.
    std::vector<MacroState> view(std::uint64_t macro, const std::vector<Walk::MacroEvent>& events, const Walk& w, const Walk::Entry& reader) const {
        std::size_t n = 0;
        while (n < events.size() && events[n].time < reader.enter) ++n;
        std::vector<MacroState> seen{stateAfter(macro, events, n, reader.file)};
        while (n < events.size() && events[n].time < reader.leave) {
            // All events of one include of the reader.
            const auto childOf = [&](const Walk::MacroEvent& e) {
                std::size_t i = e.entry;
                while (i != Walk::kNone && w.files[i].parent != Walk::kNone && w.files[w.files[i].parent].file != reader.file) i = w.files[i].parent;
                return i;
            };
            const std::size_t child = childOf(events[n]);
            while (n < events.size() && events[n].time < reader.leave && childOf(events[n]) == child) ++n;
            MacroState next = stateAfter(macro, events, n, reader.file);
            if (next != seen.back()) seen.push_back(std::move(next));
        }
        return seen;
    }
    // For the log.
    std::string macroName(std::uint64_t macro) const {
        if (!diag::enabled(diag::Level::Debug)) return {};
        std::call_once(namesOnce_, [&] {
            const auto add = [&](const HeaderScan& s, const std::string& where) {
                for (const auto& i : s.items)
                    if (i.kind != HeaderScan::Kind::Include) names_.try_emplace(macroId(i.name), i.name + where);
            };
            for (const auto& s : scans_)
                if (s) add(*s, "");
            for (const auto& [path, f] : systemFiles_) add(f.scan, std::format(" ({})", path));
        });
        const auto it = names_.find(macro);
        return it == names_.end() ? "a macro" : it->second;
    }
    // Why some file sees another definition of the macro when the source `s`
    // uses the precompiled header `p`; empty: none does.
    std::string differs(std::uint64_t macro, const Walk& p, const Source& s) const {
        const auto readers = readersOf_.find(macro);
        if (readers == readersOf_.end()) return {};
        static const std::vector<Walk::MacroEvent> kNoEvents;
        const auto eventsIn = [&](const Walk& w) -> const std::vector<Walk::MacroEvent>& {
            const auto it = w.byMacro.find(macro);
            return it == w.byMacro.end() ? kNoEvents : it->second;
        };
        const auto& before = eventsIn(s.visit->walk);
        const auto& first = eventsIn(p);
        // Mostly the precompiled header brings the first ones, in the same order.
        const std::size_t n = first.size();
        bool prefix = n <= before.size();
        for (std::size_t i = 0; i < before.size() && prefix; ++i)
            prefix = p.reads(before[i].owner) == (i < n) && (i >= n || before[i].file == first[i].file);
        std::vector<Walk::MacroEvent> after;  // in the source with the precompiled header, when needed
        const auto fill = [&] {
            if (!after.empty()) return;
            after = first;
            for (auto& e : after) e.time = -1;
            for (const auto& e : before)
                if (!p.reads(e.owner)) after.push_back(e);
        };
        bool sameOrder = prefix;
        if (!prefix) {
            fill();
            sameOrder = std::ranges::equal(before, after, {}, &Walk::MacroEvent::file, &Walk::MacroEvent::file);
        }
        const auto until = [](const std::vector<Walk::MacroEvent>& events, int time) {
            return std::ranges::partition_point(events, [&](const auto& e) { return e.time < time; }) - events.begin();
        };
        for (const auto f : readers->second) {
            const auto* there = s.visit->walk.find(f);
            if (!there) continue;
            const auto* here = p.find(f);
            if (sameOrder) {
                const auto enter = until(before, there->enter), leave = until(before, there->leave);
                if (here ? enter == until(first, here->enter) && leave == until(first, here->leave)
                    : prefix ? enter >= static_cast<std::ptrdiff_t>(n)
                             : enter == until(after, there->enter) && leave == until(after, there->leave)) continue;
            }
            if (!here) fill();
            const auto was = view(macro, before, s.visit->walk, *there);
            const auto is = here ? view(macro, first, p, *here) : view(macro, after, s.visit->walk, *there);
            // One change may come earlier now, at the start of the file: what
            // uses the macro stands after the include that defines it.
            if (was != is && (was.back() != is.back() || was.size() > 2 || is.size() > 2)) return std::format("{} sees another definition of {}", paths_[f], macroName(macro));
        }
        return {};
    }

    // Why `s` cannot use the precompiled header `c` made with the settings of
    // `owner`; empty: it can. It can when it reads all of its headers anyway,
    // and each header, in `c` or not, sees the same macros as without it.
    std::string unusable(Candidate& c, const Source& owner, const Source& s) {
        // First: only then its files are known with these include folders.
        for (const auto r : c.roots)
            if (!std::ranges::binary_search(s.visit->sure, r)) return paths_[r] + " is not included";
        const Walk& p = walkOf(c, owner.dirs);
        if (s.dirs != owner.dirs && !std::ranges::equal(walkOf(c, s.dirs).files, p.files, {}, &Walk::Entry::file, &Walk::Entry::file))
            return "its include folders lead to other headers";
        if (s.target != owner.target && relevantDefines(c, p, s) != relevantDefines(c, p, owner)) return "its defines differ";
        // The rest is the same for every target.
        const auto key = std::tuple(c.roots, owner.dirs, s.visit);
        {
            const std::lock_guard lock(checkedMutex_);
            if (const auto it = checked_.find(key); it != checked_.end()) return it->second;
        }
        auto [why, macro] = mismatch(c, p, s);
        const std::lock_guard lock(checkedMutex_);
        if (macro != kUnseen && std::ranges::find(newSuspects_, macro) == newSuspects_.end()) newSuspects_.push_back(macro);
        return checked_.emplace(key, std::move(why)).first->second;
    }
    // Why a file of `s` or of `c` would be read otherwise, and the macro in question.
    std::pair<std::string, std::uint64_t> mismatch(const Candidate& c, const Walk& p, const Source& s) {
        // What failed before mostly does again.
        for (const auto macro : suspects_)
            if (p.byMacro.contains(macro) || (has(c.reads, macro) && s.visit->walk.byMacro.contains(macro)))
                if (auto why = differs(macro, p, s); !why.empty()) return {std::move(why), macro};
        int last = 0;
        for (const auto& f : p.files) {
            const auto* e = s.visit->walk.find(f.file);
            if (!e) return {paths_[f.file] + " is not read", kUnseen};
            if (e->nested && !f.nested && scan(f.file).codeBytes > 0) return {paths_[f.file] + " is included inside braces", kUnseen};
            last = std::max(last, e->leave);
        }
        for (const auto& e : s.visit->walk.events)
            if (e.macro == kUnseen && e.time < last && !p.reads(e.file)) return {paths_[e.file] + " may define macros that it uses", kUnseen};
        for (const auto& e : p.events) {
            if (e.macro != kUnseen) continue;
            const int inSource = s.visit->unseenAt.at(e.file);
            for (const auto& there : s.visit->walk.files) {
                const auto* here = p.find(there.file);
                if (there.file != e.file && (here ? e.time < here->leave : true) != (inSource < there.leave))
                    return {std::format("{} and {} come in another order", paths_[e.file], paths_[there.file]), kUnseen};
            }
        }
        for (const auto& [macro, events] : p.byMacro)
            if (auto why = differs(macro, p, s); !why.empty()) return {std::move(why), macro};
        for (const auto& [macro, events] : s.visit->walk.byMacro)
            if (events.front().time < last && has(c.reads, macro) && !p.byMacro.contains(macro))
                if (auto why = differs(macro, p, s); !why.empty()) return {std::move(why), macro};
        return {std::string(), kUnseen};
    }

    // ---- one set of compile settings
    struct Chosen {
        Candidate c;
        std::vector<std::size_t> users;
        std::size_t owner = kNone;        // the source whose settings compile it
        std::size_t base = kNone;         // adds to that one, which comes before it
        std::vector<FileId> headers{};    // choose(): all it holds
    };
    void decide(const std::string& key, std::vector<Source>& sources, ProjectPchState& next) {
        std::vector<Chosen> chosen;
        std::vector<std::optional<std::size_t>> of(sources.size());
        const auto before = state_.decided.find(key);
        // Decided once; again only when there is much more to compile than then.
        const bool keep = before != state_.decided.end() && sources.size() < before->second + before->second / 2 + 8;
        std::set<std::size_t> targets;
        for (const auto& s : sources) targets.insert(s.target);
        for (const auto t : targets) {
            auto& target = pm_.targets[t];
            const auto old = state_.stdHeaders.find(target.name);
            if (keep && old != state_.stdHeaders.end()) target.pch->stdHeaders = old->second;
            else state_.stdHeaders[target.name] = target.pch->stdHeaders;
        }
        if (keep) reuse(key, sources, chosen, of);
        else choose(sources, chosen, of);
        next.decided[key] = keep ? before->second : sources.size();

        std::set<std::string> stdHeaders;
        for (const auto t : targets) stdHeaders.insert(pm_.targets[t].pch->stdHeaders.begin(), pm_.targets[t].pch->stdHeaders.end());
        const std::string root = fp::normalizePath(platform::toUtf8(pm_.root));
        const auto needed = neededOf(chosen);
        std::vector<std::size_t> pchOf(chosen.size()), groupOf(chosen.size());
        for (std::size_t k = 0; k < chosen.size(); ++k) {
            if (!needed[k]) continue;
            auto& ch = chosen[k];
            const Source& owner = sources[ch.owner];
            const Target& ot = pm_.targets[owner.target];
            ProjectPch out;
            out.compile = stdPchOptions(ot.compile);
            out.compile.includes = ot.compile.includes;
            for (const auto& d : relevantDefines(ch.c, walkOf(ch.c, owner.dirs), owner))
                if (std::ranges::find(out.compile.defines, d) == out.compile.defines.end()) out.compile.defines.push_back(d);
            out.stdHeaders.assign(stdHeaders.begin(), stdHeaders.end());
            out.quietMacros = ot.pch->quietMacros;
            out.genHeaderDeps = ot.genHeaderDeps;
            std::string id = key;
            ProjectPchState::Group g{.key = key, .roots = {}, .sources = {}};
            for (const auto r : ch.c.roots) {
                out.roots.push_back(paths_[r]);
                id += "\n" + fp::mapRoot(paths_[r], root, "$SRC");
            }
            for (const auto& d : out.compile.defines) id += "\nD" + d;
            if (ch.base != kNone) {
                out.base = pchOf[ch.base];
                g.base = groupOf[ch.base];
                id += "\nbase " + pm_.projectPchs[*out.base].name;
            }
            out.name = fp::hashBytes(id).hexPrefix(12);
            g.roots = out.roots;
            for (const auto u : ch.users) {
                pm_.targets[sources[u].target].sources[sources[u].index].projectPch = pm_.projectPchs.size();
                g.sources.insert(paths_[sources[u].file]);
            }
            diag::debug("project PCH {}: {} for {} sources", out.name, fp::relativeTo(out.roots.front(), root, target_.windows), ch.users.size());
            groupOf[k] = next.groups.size();
            pchOf[k] = pm_.projectPchs.size();
            next.groups.push_back(std::move(g));
            pm_.projectPchs.push_back(std::move(out));
        }
    }

    // One without users stays as long as another one adds to it.
    static std::vector<char> neededOf(const std::vector<Chosen>& chosen) {
        std::vector<char> needed(chosen.size());
        for (std::size_t k = chosen.size(); k-- > 0;) {
            needed[k] = needed[k] || !chosen[k].users.empty();
            if (needed[k] && chosen[k].base != kNone) needed[chosen[k].base] = true;
        }
        return needed;
    }

    // The earlier choice, without the sources it no longer fits; the others join where they can.
    void reuse(const std::string& key, const std::vector<Source>& sources, std::vector<Chosen>& chosen,
               std::vector<std::optional<std::size_t>>& of) {
        std::vector<const std::set<std::string>*> members;
        std::map<std::size_t, std::size_t> kept;  // group -> chosen
        for (std::size_t i = 0; i < state_.groups.size(); ++i) {
            const auto& g = state_.groups[i];
            if (g.key != key || g.roots.empty() || !std::ranges::all_of(g.roots, [&](const auto& r) { return isSystemName(r) || exists(r); })) continue;
            std::vector<FileId> roots;
            for (const auto& r : g.roots) roots.push_back(idOf(r));
            if (!std::ranges::all_of(roots, [&](FileId r) { return scan(r).guarded; })) continue;
            kept[i] = chosen.size();
            chosen.push_back({makeCandidate(std::move(roots), 0), {}});
            if (const auto b = g.base ? kept.find(*g.base) : kept.end(); b != kept.end()) chosen.back().base = b->second;
            members.push_back(&g.sources);
        }
        // The settings of its first member compile it, so members come first.
        for (const bool member : {true, false}) {
            if (!member) settleBases(sources, chosen);
            for (std::size_t s = 0; s < sources.size(); ++s) {
                if (of[s]) continue;
                double best = -1;
                for (std::size_t k = 0; k < chosen.size(); ++k) {
                    auto& ch = chosen[k];
                    if (member ? !members[k]->contains(paths_[sources[s].file]) : ch.owner == kNone) continue;
                    const Source& owner = sources[ch.owner == kNone ? s : ch.owner];
                    if (const auto why = unusable(ch.c, owner, sources[s]); !why.empty()) {
                        if (member) diag::debug("project PCH: not for {} any more: {}", paths_[sources[s].file], why);
                        continue;
                    }
                    if (ch.c.weight == 0)
                        for (const auto& f : walkOf(ch.c, owner.dirs).files) ch.c.weight += static_cast<double>(scan(f.file).codeBytes);
                    if (ch.c.weight > best) {
                        best = ch.c.weight;
                        of[s] = k;
                    }
                }
                if (!of[s]) continue;
                chosen[*of[s]].users.push_back(s);
                if (chosen[*of[s]].owner == kNone) chosen[*of[s]].owner = s;
            }
        }
        for (auto& ch : chosen) std::ranges::sort(ch.users);
    }
    // Drops the bases that no longer fit what adds to them. One without
    // sources of its own takes the settings of the first that does.
    void settleBases(const std::vector<Source>& sources, std::vector<Chosen>& chosen) {
        for (std::size_t k = chosen.size(); k-- > 0;) {
            auto& ch = chosen[k];
            if (ch.base == kNone) continue;
            auto& base = chosen[ch.base];
            if (ch.owner == kNone) continue;
            if (!unusable(base.c, sources[base.owner == kNone ? ch.owner : base.owner], sources[ch.owner]).empty()) ch.base = kNone;
            else if (base.owner == kNone) base.owner = ch.owner;
        }
    }

    // Greedy: again and again the precompiled header that saves the most on
    // top of those already chosen. Candidates are the sets of headers that all
    // sources including some header have in common.
    void choose(const std::vector<Source>& sources, std::vector<Chosen>& chosen, std::vector<std::optional<std::size_t>>& of) {
        const std::size_t words = (sources.size() + 63) / 64;
        std::map<FileId, Bits> usersOf;
        for (std::size_t s = 0; s < sources.size(); ++s)
            for (const auto h : sources[s].visit->sure) {
                auto& b = usersOf[h];
                b.resize(words);
                b[s / 64] |= std::uint64_t{1} << (s % 64);
            }
        const bool extends = std::ranges::all_of(sources, [&](const Source& s) { return tc_.pchExtends(pm_.targets[s.target].compile); });
        const bool gcc = !extends && !target_.windows;
        const double startCost = extends ? kPchStart : gcc ? kPchBaseGcc : kPchBase, minGain = extends ? kMinGainExtending : kMinGain;
        const double factor = gcc ? kPchFactorGcc : kPchFactor;
        struct Option {
            Bits users;
            std::vector<FileId> headers;
            double weight = 0;
            std::size_t base = kNone;  // of `chosen`: the biggest one it holds all of
            std::optional<double> gain{};  // until the next one is chosen
        };
        const auto findBase = [&](Option& o, std::size_t from) {
            for (std::size_t k = from; extends && k < chosen.size(); ++k)
                if ((o.base == kNone || chosen[k].c.weight > chosen[o.base].c.weight) && std::ranges::includes(o.headers, chosen[k].headers)) o.base = k;
        };
        const auto weightOf = [&](std::size_t k) { return k == kNone ? 0.0 : chosen[k].c.weight; };
        const auto optionFor = [&](const Bits& users) {
            Option o{users, {}, 0};
            for (const auto& [h, b] : usersOf) {
                bool all = true;
                for (std::size_t w = 0; w < words && all; ++w) all = (users[w] & ~b[w]) == 0;
                if (!all) continue;
                o.headers.push_back(h);
                o.weight += static_cast<double>(scan(h).codeBytes);
            }
            findBase(o, 0);
            return o;
        };
        std::set<Bits> tried;
        std::vector<Option> options;
        const auto add = [&](const Bits& users) {
            if (tried.insert(users).second) options.push_back(optionFor(users));
        };
        for (const auto& [h, b] : usersOf) add(b);
        std::vector<double> saved(sources.size(), target_.windows && !extends ? kUseCostWindows : 0);
        while (!options.empty()) {
            double best = 0;
            std::size_t at = 0;
            for (std::size_t k = 0; k < options.size(); ++k) {
                auto& gain = options[k].gain;
                if (!gain) {
                    gain = -factor * (options[k].weight - weightOf(options[k].base)) - startCost;
                    for (std::size_t s = 0; s < sources.size(); ++s)
                        if (options[k].users[s / 64] >> (s % 64) & 1) *gain += std::max(0.0, options[k].weight - saved[s]);
                }
                if (k == 0 || *gain > best) {
                    best = *gain;
                    at = k;
                }
            }
            if (best < minGain) break;
            Option o = std::move(options[at]);
            options.erase(options.begin() + static_cast<std::ptrdiff_t>(at));
            std::vector<std::size_t> users;
            for (std::size_t s = 0; s < sources.size(); ++s)
                if (o.users[s / 64] >> (s % 64) & 1) users.push_back(s);
            const Source& owner = sources[users.front()];
            std::vector<FileId> roots = rootsOf(o.headers, owner);
            if (roots.empty()) continue;
            if (o.base != kNone && !unusable(chosen[o.base].c, sources[chosen[o.base].owner], owner).empty()) o.base = kNone;
            if (o.base != kNone) {  // what it holds already comes first
                std::vector<FileId> all = chosen[o.base].c.roots;
                std::ranges::copy_if(roots, std::back_inserter(all), [&](FileId r) { return !std::ranges::binary_search(chosen[o.base].headers, r); });
                roots = std::move(all);
            }
            Candidate c = makeCandidate(std::move(roots), o.weight);
            Bits ok(words), rest(words);
            std::size_t n = 0;
            std::vector<std::string> whys(users.size());
            for (const auto s : users) walkOf(c, sources[s].dirs);  // not from several threads
            walkOf(c, owner.dirs);
            platform::forEachRange(users.size(), [&](std::size_t from, std::size_t to) {
                for (std::size_t i = from; i < to; ++i) whys[i] = unusable(c, owner, sources[users[i]]);
            }, 8);
            // Only now, so that the reasons in the log don't depend on the threads.
            std::ranges::sort(newSuspects_);
            for (const auto m : newSuspects_) {
                std::erase(suspects_, m);
                suspects_.insert(suspects_.begin(), m);
            }
            newSuspects_.clear();
            suspects_.resize(std::min<std::size_t>(suspects_.size(), 16));
            for (std::size_t i = 0; i < users.size(); ++i)
                if (const auto s = users[i]; whys[i].empty()) {
                    ok[s / 64] |= std::uint64_t{1} << (s % 64);
                    ++n;
                } else {
                    rest[s / 64] |= std::uint64_t{1} << (s % 64);
                    diag::debug("project PCH of {}: not for {}: {}", paths_[c.roots.front()], paths_[sources[s].file], whys[i]);
                }
            if (n < users.size()) {
                // Each part alone may have more in common, or settings of its own.
                if (n > 0) {
                    add(ok);
                    add(rest);
                }
                continue;
            }
            std::vector<std::size_t> mine;
            for (const auto s : users)
                if (o.weight > saved[s]) {
                    saved[s] = o.weight;
                    if (of[s]) std::erase(chosen[*of[s]].users, s);
                    of[s] = chosen.size();
                    mine.push_back(s);
                }
            chosen.push_back({std::move(c), std::move(mine), users.front(), o.base, o.headers});
            for (auto& other : options) {
                findBase(other, chosen.size() - 1);
                other.gain.reset();
            }
        }
        // A later choice can leave an earlier one with too few sources. Last
        // ones first: what adds to another counts as a user of it.
        for (std::size_t k = chosen.size(); k-- > 0;) {
            const std::size_t base = chosen[k].base;
            const double weight = chosen[k].c.weight - weightOf(base);
            const auto children = std::ranges::count(chosen, k, &Chosen::base);
            if ((static_cast<double>(chosen[k].users.size()) + factor * static_cast<double>(children)) * weight >=
                factor * weight + startCost + minGain)
                continue;
            for (auto& ch : chosen)
                if (ch.base == k) ch.base = base;
            chosen[k].base = kNone;
            for (const auto s : std::exchange(chosen[k].users, {})) {
                std::optional<std::size_t> to;
                for (std::size_t j = 0; j < chosen.size(); ++j)
                    if (j != k && !chosen[j].users.empty() && (!to || chosen[j].c.weight > chosen[*to].c.weight) &&
                        unusable(chosen[j].c, sources[chosen[j].owner], sources[s]).empty())
                        to = j;
                of[s] = to;
                if (to) chosen[*to].users.push_back(s);
            }
        }
        // As reuse() would on the next plan.
        const auto needed = neededOf(chosen);
        for (std::size_t s = 0; s < sources.size(); ++s) {
            if (of[s]) continue;
            for (std::size_t k = 0; k < chosen.size(); ++k)
                if (needed[k] && (!of[s] || chosen[k].c.weight > chosen[*of[s]].c.weight) &&
                    unusable(chosen[k].c, sources[chosen[k].owner], sources[s]).empty())
                    of[s] = k;
            if (of[s]) chosen[*of[s]].users.push_back(s);
        }
        for (auto& ch : chosen) std::ranges::sort(ch.users);
    }
    // The headers of the set that no other one of it includes, in the order of
    // `first`. A header without an include guard would be read twice, so it
    // only counts through others.
    std::vector<FileId> rootsOf(const std::vector<FileId>& headers, const Source& first) {
        std::set<FileId> covered;
        std::vector<FileId> roots;
        for (const auto& f : first.visit->walk.files) {
            if (!std::ranges::binary_search(headers, f.file) || !scan(f.file).guarded || covered.contains(f.file)) continue;
            const auto [it, isNew] = sureHeaders_.try_emplace({f.file, first.dirs});
            if (isNew) sureHeaders(f.file, first.dirs, it->second);
            std::erase_if(roots, [&](FileId r) { return it->second.contains(r); });
            covered.insert(it->second.begin(), it->second.end());
            roots.push_back(f.file);
        }
        return roots;
    }

    ProjectModel& pm_;
    const tc::Toolchain& tc_;
    const std::set<std::string>& unsafe_;
    ProjectPchState& state_;
    ScanTarget target_;
    std::unordered_map<std::string, FileId> ids_;
    std::vector<std::string> paths_;
    std::vector<std::unique_ptr<HeaderScan>> scans_;
    std::set<std::uint64_t> defined_;  // by any file read
    std::vector<std::vector<std::uint64_t>> reads_;  // by file: findReads()
    std::unordered_map<std::uint64_t, std::vector<FileId>> readersOf_;
    std::unordered_map<std::uint64_t, std::uint64_t> alike_;  // macro -> the one that stands for it: findAlike()
    std::deque<std::optional<std::vector<Step>>> steps_;  // by file
    std::vector<std::deque<std::optional<std::vector<Lead>>>> leads_;  // by include folders and file
    bool sideBySide_ = false;
    std::atomic<bool> missed_ = false;
    std::set<std::pair<FileId, std::size_t>> discovered_;  // files that may be read, and the include folders
    std::unordered_map<std::string, bool> isFile_;
    std::vector<std::string> systemDirs_;  // Windows
    std::vector<std::string> unixDirs_;    // the same elsewhere, for macrosOfMissing()
    std::map<std::string, std::optional<std::vector<std::uint64_t>>> missing_;  // by header
    std::unordered_map<std::string, std::optional<std::string>> systemTexts_;  // while collect() runs
    std::optional<ScanCache> cache_;
    std::unordered_map<std::string, SystemFile> systemFiles_;
    bool systemIdentifiers_ = false;       // whether their identifiers are read as well
    std::unordered_map<std::uint64_t, std::vector<const std::string*>> systemDefiners_;  // macro -> files (of systemFiles_)
    std::map<FileId, SystemHeader> systemHeaders_;
    std::map<FileId, std::vector<std::uint64_t>> systemMacros_;  // those that another file reads
    std::map<std::pair<FileId, std::size_t>, bool> systemKnown_;
    std::unordered_set<std::string> systemTargets_;  // paths of system files
    std::set<std::uint64_t> reserved_;     // of the macros in project files: names with a leading _
    std::map<std::string, std::string> fingerprints_;
    std::set<std::uint64_t> libraryMacros_;  // of the C library (Windows)
    bool allKnown_ = false;                // Windows: no file defines macros that were not seen
    std::set<std::uint64_t> commandLine_;  // macros that targets define
    std::set<std::string> generated_;  // headers that steps of the build write
    std::vector<std::vector<tc::IncludeDir>> dirs_;
    std::vector<std::map<std::pair<std::string, std::string>, std::optional<FileId>>> resolved_;  // by include folders
    std::map<std::string, std::vector<Source>> byKey_;
    std::map<std::pair<FileId, std::size_t>, Visit> visits_;  // by file and include folders
    std::map<std::pair<FileId, std::size_t>, std::set<FileId>> sureHeaders_;
    std::map<std::tuple<std::vector<FileId>, std::size_t, const Visit*>, std::string> checked_;  // unusable()
    std::vector<std::uint64_t> suspects_, newSuspects_;  // macros that kept a source out
    std::mutex checkedMutex_;
    mutable std::once_flag namesOnce_;
    mutable std::unordered_map<std::uint64_t, std::string> names_;  // for the log
};

}  // namespace

void chooseProjectPchs(ProjectModel& pm, const tc::Toolchain& tc, const std::set<std::string>& unsafe, ProjectPchState& state,
                       const std::filesystem::path& scanCache) {
    Chooser(pm, tc, unsafe, state, scanCache).run();
}

}  // namespace windhover::model
