#include <cmakeplus/model/project_pch.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/std_headers.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

namespace cmakeplus::model {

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
std::optional<bool> knownMacro(std::string_view name, const ScanTarget& t) {
    if (name == "__cplusplus") return true;
    // Tools that read headers and are not the compiler, and targets CMake+ does not build for.
    for (const auto n : {"SWIG", "RC_INVOKED", "Q_MOC_RUN", "DOXYGEN_SHOULD_SKIP_THIS", "__CUDACC__", "__EMSCRIPTEN__", "__ANDROID__",
                         "__CYGWIN__", "__MINGW32__", "__MINGW64__", "__FreeBSD__", "__OpenBSD__", "__NetBSD__", "__sun"})
        if (name == n) return false;
    for (const auto n : {"_WIN32", "_MSC_VER"})
        if (name == n) return t.windows;
    for (const auto n : {"WIN32", "_WIN64", "WIN64", "_WINDOWS"})
        if (name == n && !t.windows) return false;
    for (const auto n : {"__ARM_NEON", "__ARM_NEON__", "__ARM_FEATURE_SVE", "__aarch64__", "__arm__", "_M_ARM", "_M_ARM64", "_M_ARM64EC"})
        if (name == n && (t.arch == "x64" || t.arch == "x86")) return false;
    for (const auto n : {"__x86_64__", "__i386__", "_M_X64", "_M_IX86", "__SSE2__"})
        if (name == n && t.arch == "arm64") return false;
    if (name == "__APPLE__") return t.apple;
    if (name == "__linux__") return !t.windows && !t.apple;
    if (name == "__clang__") return t.clang;
    if (name == "__GNUC__") return !t.msvc;
    return std::nullopt;
}

// The value of an #if expression as far as knownMacro() decides it. Anything
// else in it makes the part it belongs to unknown.
class Condition {
public:
    using Value = std::optional<long long>;
    Condition(std::string_view text, const ScanTarget& t) : s_(text), t_(t) {}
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
                const auto known = knownMacro(of, t_);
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
            return knownMacro(name, t_) == false ? Value(0) : std::nullopt;  // undefined names count as 0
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
    bool failed_ = false;
};

class Scanner {
public:
    Scanner(std::string_view text, const ScanTarget& target) : s_(text), target_(target) {}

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
    };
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
            out_.identifiers.push_back(macroId(id));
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

        if (word == "if" || word == "ifdef" || word == "ifndef") {
            open(word, d);
        } else if (word == "elif" || word == "else" || word == "elifdef" || word == "elifndef") {
            if (frames_.empty()) return;
            Frame& f = frames_.back();
            if (f.guard) guard_ = Guard::No;
            if (f.now == true) f.taken = true;
            if (!f.now) f.unknown = true;
            std::optional<bool> v = true;
            if (word == "elif") v = Condition(d, target_).eval();
            else if (word != "else") {
                v = knownMacro(identAt(d), target_);
                if (v && word == "elifndef") v = !*v;
            }
            if (word != "else" && f.outer != false && !f.taken) read(d);
            f.now = f.taken || f.outer == false ? std::optional(false) : v == false ? v : f.unknown || !f.outer ? std::nullopt : v;
        } else if (word == "endif") {
            if (frames_.empty()) return;
            if (frames_.back().guard && guard_ == Guard::Open) guard_ = Guard::Closed;
            frames_.pop_back();
        } else if (dead()) {
            return;
        } else if (word == "define" || word == "undef") {
            const auto name = identAt(d);
            if (guard_ == Guard::Maybe && word == "define" && name == guardName_) {
                guard_ = Guard::Open;
                return;
            }
            out_.items.push_back({.kind = word == "define" ? HeaderScan::Kind::Define : HeaderScan::Kind::Undef, .name = std::string(name)});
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
            out_.items.push_back(std::move(it));
        } else if (word == "pragma") {
            if (d == "once") out_.guarded = true;
            else if (d.starts_with("pack")) out_.items.push_back({.kind = HeaderScan::Kind::Pack, .name = {}});
        }
        if (guard_ == Guard::Maybe && word != "if" && word != "ifndef") guard_ = Guard::No;
    }

    void open(std::string_view word, std::string_view d) {
        std::optional<bool> v;
        std::string_view guard;
        if (word == "if") {
            v = Condition(d, target_).eval();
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
            v = knownMacro(identAt(d), target_);
            if (v && word == "ifndef") v = !*v;
            if (word == "ifndef") guard = identAt(d);
        }
        Frame f;
        f.outer = active();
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
        if (guard_ == Guard::Closed || guard_ == Guard::None || guard_ == Guard::Maybe) guard_ = Guard::No;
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
            } else if (!dead()) {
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
    std::size_t i_ = 0;
    HeaderScan out_;
    std::vector<Frame> frames_;
    int depth_ = 0;
    Guard guard_ = Guard::None;
    std::string guardName_;
};

}  // namespace

std::uint64_t macroId(std::string_view name) noexcept {
    std::uint64_t h = 14695981039346656037ull;
    for (const char c : name) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return h;
}

HeaderScan scanHeader(std::string_view text, const ScanTarget& target) { return Scanner(text, target).run(); }

ScanTarget scanTargetOf(const tc::Toolchain& tc) {
    ScanTarget t;
    t.msvc = tc.family() == tc::Family::Msvc || tc.family() == tc::Family::ClangCl;
    t.clang = tc.family() == tc::Family::Clang || tc.family() == tc::Family::ClangCl;
    const auto info = tc.packageBuildInfo();
    t.windows = info.system == "windows";
    t.apple = info.system == "osx";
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
    o.stdModule.reset();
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
    std::string o = "cmakeplus-project-pch 2\n";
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
    if (!text.starts_with("cmakeplus-project-pch 2\n") || !text.ends_with("\nEND\n")) return st;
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
constexpr double kMinGain = 1'000'000;  // the sources wait for it, so it has to save clearly more
// Where one can add to another (Naming::pchExtends), only its new headers cost anything. A lower
// minimum made abseil and re2 no faster, a higher one slower.
constexpr double kPchStart = 60'000;
constexpr double kMinGainExtending = 60'000;
constexpr std::size_t kNone = static_cast<std::size_t>(-1);

using FileId = std::uint32_t;
constexpr std::uint64_t kUnseen = 0;  // stands for macros nobody can list, see Chooser::unseen()
using Bits = std::vector<std::uint64_t>;

bool has(const std::vector<std::uint64_t>& sorted, std::uint64_t id) { return std::ranges::binary_search(sorted, id); }

// The files that a source, or a precompiled header, reads: in order, each once.
struct Walk {
    struct Entry {
        FileId file;
        int enter = 0, leave = 0;
        bool nested = false;
    };
    struct MacroEvent {
        std::uint64_t macro;
        FileId file;
        int time;
        bool undef;
    };
    std::vector<Entry> files;
    std::unordered_map<FileId, std::size_t> at;  // -> index in files
    std::vector<MacroEvent> events;
    bool unresolved = false;  // includes a header that was not found (system headers)
    [[nodiscard]] const Entry* find(FileId f) const {
        const auto it = at.find(f);
        return it == at.end() ? nullptr : &files[it->second];
    }
};

struct Source {
    std::size_t target, index;  // in the model
    FileId file;
    std::size_t dirs;           // include folders, see Chooser::dirs_
    Walk walk;
    std::map<std::pair<FileId, std::uint64_t>, int> firstTime;  // of each file's macros in it
    std::vector<FileId> sure;   // sorted: headers it always includes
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
    Chooser(ProjectModel& pm, const tc::Toolchain& tc, const std::set<std::string>& unsafe, ProjectPchState& state)
        : pm_(pm), tc_(tc), unsafe_(unsafe), state_(state), target_(scanTargetOf(tc)) {}

    void run() {
        collect();
        findReads();
        ProjectPchState next;
        for (auto& [key, sources] : byKey_) decide(key, sources, next);
        for (const auto& t : pm_.targets)
            if (const auto it = state_.stdHeaders.find(t.name); it != state_.stdHeaders.end()) next.stdHeaders.insert(*it);
        for (FileId f = 0; f < paths_.size(); ++f)
            if (scans_[f]) next.files[paths_[f]] = scanFingerprint(*scans_[f]);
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

    void visit(FileId f, std::size_t dirs, bool nested, Walk& w, int& time) {
        if (w.at.contains(f)) return;
        w.at.emplace(f, w.files.size());
        const std::size_t self = w.files.size();
        w.files.push_back({f, time++, 0, nested});
        // By index: scanning another file must not move the items of this one (they are behind a pointer).
        const HeaderScan& s = scan(f);
        if (generated_.contains(paths_[f])) unseen(w, f, time);
        for (const auto& it : s.items) {
            if (it.kind == HeaderScan::Kind::Define || it.kind == HeaderScan::Kind::Undef) {
                w.events.push_back({macroId(it.name), f, time++, it.kind == HeaderScan::Kind::Undef});
            } else if (it.kind == HeaderScan::Kind::Include) {
                if (!it.quoted && isStandardHeader(it.name)) continue;
                if (const auto h = resolve(f, it, dirs)) visit(*h, dirs, nested || it.nested, w, time);
                else {
                    if (isCHeader(it.name)) continue;  // reads only reserved names, see stdPchOptions()
                    w.unresolved = true;
                    // <windows.h> and what comes with it define thousands of macros. shortcut: a system
                    // header elsewhere counts as harmless; find and scan those when one is not.
                    if (!target_.windows) continue;
                    const FileId h2 = idOf("<" + it.name + ">");
                    if (!w.at.try_emplace(h2, w.files.size()).second) continue;
                    w.files.push_back({h2, time, time, nested || it.nested});
                    ++time;
                    unseen(w, h2, time);
                }
            }
        }
        w.files[self].leave = time++;
    }
    // `f` may define macros that cannot be told now. As every file could use
    // one, a precompiled header must not move any header past it.
    void unseen(Walk& w, FileId f, int& time) { w.events.push_back({kUnseen, f, time++, false}); }
    static bool isCHeader(std::string_view name) { return name.ends_with(".h") && isStandardHeader("c" + std::string(name.substr(0, name.size() - 2))); }
    void sureHeaders(FileId f, std::size_t dirs, std::set<FileId>& out) {
        for (const auto& it : scan(f).items) {
            if (it.kind != HeaderScan::Kind::Include || !it.sure || (!it.quoted && isStandardHeader(it.name))) continue;
            if (const auto h = resolve(f, it, dirs); h && out.insert(*h).second) sureHeaders(*h, dirs, out);
        }
    }

    // ---- sources by compile settings
    void collect() {
        for (const auto& t : pm_.targets) generated_.insert(t.genHeaderDeps.begin(), t.genHeaderDeps.end());
        std::map<std::vector<std::string>, std::size_t> dirIds;
        for (std::size_t t = 0; t < pm_.targets.size(); ++t) {
            Target& target = pm_.targets[t];
            if (!target.projectPch || !target.pch) continue;
            if (shadowsStdHeader(target.compile, target.pch->stdHeaders)) continue;
            std::vector<std::string> list;
            for (const auto& d : target.compile.includes) list.push_back(d.path);
            const auto [dir, isNew] = dirIds.try_emplace(list, dirs_.size());
            if (isNew) {
                dirs_.push_back(target.compile.includes);
                resolved_.emplace_back();
            }
            const std::string key = keyOf(target);
            for (std::size_t i = 0; i < target.sources.size(); ++i) {
                const auto& src = target.sources[i];
                if (src.language != tc::Language::Cxx || src.pchExcluded || unsafe_.contains(src.path) || !exists(src.path)) continue;
                Source s{t, i, idOf(src.path), dir->second, {}, {}, {}};
                if (packsBeforeIncludes(scan(s.file))) continue;
                int time = 0;
                visit(s.file, s.dirs, false, s.walk, time);
                for (const auto& e : s.walk.events) s.firstTime.try_emplace({e.file, e.macro}, e.time);
                std::set<FileId> sure;
                sureHeaders(s.file, s.dirs, sure);
                sure.erase(s.file);
                s.sure.assign(sure.begin(), sure.end());
                byKey_[key].push_back(std::move(s));
            }
        }
    }
    // Of the identifiers in each file, those that are macros anywhere.
    void findReads() {
        std::set<std::uint64_t> names;
        for (const auto& s : scans_)
            if (s)
                for (const auto& it : s->items) {
                    if (it.kind == HeaderScan::Kind::Define) defined_.insert(macroId(it.name));
                    if (it.kind == HeaderScan::Kind::Define || it.kind == HeaderScan::Kind::Undef) names.insert(macroId(it.name));
                }
        for (const auto& t : pm_.targets)
            for (const auto& d : t.compile.defines) names.insert(macroId(std::string_view(d).substr(0, d.find('='))));
        reads_.resize(scans_.size());
        for (std::size_t f = 0; f < scans_.size(); ++f)
            if (scans_[f]) {
                std::ranges::set_intersection(scans_[f]->identifiers, names, std::back_inserter(reads_[f]));
                reads_[f].insert(std::ranges::lower_bound(reads_[f], kUnseen), kUnseen);
                for (const auto m : reads_[f]) readersOf_[m].push_back(static_cast<FileId>(f));
            }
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
            for (const auto r : c.roots) visit(r, dirs, false, it->second, time);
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
    std::vector<std::string> relevantDefines(const Candidate& c, const Walk& w, const Source& s) const {
        std::vector<std::string> out;
        for (const auto& d : pm_.targets[s.target].compile.defines) {
            const std::string name = d.substr(0, d.find('='));
            // Headers that were not found (of the system) may read any name but
            // those that CMake and Visual Studio make up for each library.
            const bool exports = name.ends_with("_EXPORTS") || name.ends_with("_EXPORT");
            if (has(c.reads, macroId(name)) || (w.unresolved && !exports)) out.push_back(d);
        }
        return out;
    }

    // Why `s` cannot use the precompiled header `c` made with the settings of
    // `owner`; empty: it can. It can when it reads all of its headers anyway,
    // and each header, in `c` or not, sees the same macros as without it.
    std::string unusable(Candidate& c, const Source& owner, const Source& s) {
        const Walk& p = walkOf(c, owner.dirs);
        for (const auto r : c.roots)
            if (!std::ranges::binary_search(s.sure, r)) return paths_[r] + " is not included";
        if (s.dirs != owner.dirs && !std::ranges::equal(walkOf(c, s.dirs).files, p.files, {}, &Walk::Entry::file, &Walk::Entry::file))
            return "its include folders lead to other headers";
        if (s.target != owner.target && relevantDefines(c, p, s) != relevantDefines(c, p, owner)) return "its defines differ";
        int last = 0;
        for (const auto& f : p.files) {
            const auto* e = s.walk.find(f.file);
            if (!e) return paths_[f.file] + " is not read";
            if (e->nested && !f.nested && scan(f.file).codeBytes > 0) return paths_[f.file] + " is included inside braces";
            last = std::max(last, e->leave);
        }
        const auto matters = [&](const Walk::MacroEvent& e) { return !e.undef || target_.windows || defined_.contains(e.macro); };
        for (const auto& e : s.walk.events) {
            // A macro from outside, which the precompiled header does not see.
            if (e.time > last || !has(c.reads, e.macro) || !matters(e) || p.at.contains(e.file)) continue;
            for (const auto f : readersOf_.at(e.macro))
                if (p.at.contains(f) && e.time < s.walk.find(f)->leave)
                    return std::format("{} defines a macro that {} uses", paths_[e.file], paths_[f]);
        }
        std::set<std::pair<FileId, std::uint64_t>> seen;
        for (const auto& e : p.events) {
            const auto readers = readersOf_.find(e.macro);
            if (readers == readersOf_.end() || !matters(e) || !seen.emplace(e.file, e.macro).second) continue;
            const int inSource = s.firstTime.at({e.file, e.macro});
            for (const auto f : readers->second) {
                const auto* there = s.walk.find(f);
                if (f == e.file || !there) continue;
                const bool sees = inSource < there->leave;
                if (const auto* here = p.find(f)) {
                    if ((e.time < here->leave) != sees) return std::format("{} and {} come in another order", paths_[e.file], paths_[f]);
                } else if (!sees) {
                    return std::format("{} uses a macro that {} defines later", paths_[f], paths_[e.file]);
                }
            }
        }
        return {};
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
        // One without users stays as long as another one adds to it.
        std::vector<char> needed(chosen.size());
        for (std::size_t k = chosen.size(); k-- > 0;) {
            needed[k] = needed[k] || !chosen[k].users.empty();
            if (needed[k] && chosen[k].base != kNone) needed[chosen[k].base] = true;
        }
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

    // The earlier choice, without the sources it no longer fits; the others join where they can.
    void reuse(const std::string& key, const std::vector<Source>& sources, std::vector<Chosen>& chosen,
               std::vector<std::optional<std::size_t>>& of) {
        std::vector<const std::set<std::string>*> members;
        std::map<std::size_t, std::size_t> kept;  // group -> chosen
        for (std::size_t i = 0; i < state_.groups.size(); ++i) {
            const auto& g = state_.groups[i];
            if (g.key != key || g.roots.empty() || !std::ranges::all_of(g.roots, [&](const auto& r) { return exists(r); })) continue;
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
            for (const auto h : sources[s].sure) {
                auto& b = usersOf[h];
                b.resize(words);
                b[s / 64] |= std::uint64_t{1} << (s % 64);
            }
        const bool extends = tc_.naming().pchExtends;
        const double startCost = extends ? kPchStart : kPchBase, minGain = extends ? kMinGainExtending : kMinGain;
        struct Option {
            Bits users;
            std::vector<FileId> headers;
            double weight = 0;
            std::size_t base = kNone;  // of `chosen`: the biggest one it holds all of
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
        std::vector<double> saved(sources.size(), 0);
        while (!options.empty()) {
            double best = 0;
            std::size_t at = 0;
            for (std::size_t k = 0; k < options.size(); ++k) {
                double gain = -kPchFactor * (options[k].weight - weightOf(options[k].base)) - startCost;
                for (std::size_t s = 0; s < sources.size(); ++s)
                    if (options[k].users[s / 64] >> (s % 64) & 1) gain += std::max(0.0, options[k].weight - saved[s]);
                if (k == 0 || gain > best) {
                    best = gain;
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
            for (const auto s : users)
                if (const auto why = unusable(c, owner, sources[s]); why.empty()) {
                    ok[s / 64] |= std::uint64_t{1} << (s % 64);
                    ++n;
                } else {
                    rest[s / 64] |= std::uint64_t{1} << (s % 64);
                    diag::debug("project PCH of {}: not for {}: {}", paths_[c.roots.front()], paths_[sources[s].file], why);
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
            for (auto& other : options) findBase(other, chosen.size() - 1);
        }
        // A later choice can leave an earlier one with too few sources. Last
        // ones first: what adds to another counts as a user of it.
        for (std::size_t k = chosen.size(); k-- > 0;) {
            const std::size_t base = chosen[k].base;
            const double weight = chosen[k].c.weight - weightOf(base);
            const auto children = std::ranges::count(chosen, k, &Chosen::base);
            if ((static_cast<double>(chosen[k].users.size()) + kPchFactor * static_cast<double>(children)) * weight >=
                kPchFactor * weight + startCost + minGain)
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
        for (auto& ch : chosen) std::ranges::sort(ch.users);
    }
    // The headers of the set that no other one of it includes, in the order of
    // `first`. A header without an include guard would be read twice, so it
    // only counts through others.
    std::vector<FileId> rootsOf(const std::vector<FileId>& headers, const Source& first) {
        std::set<FileId> covered;
        std::vector<FileId> roots;
        for (const auto& f : first.walk.files) {
            if (!std::ranges::binary_search(headers, f.file) || !scan(f.file).guarded || covered.contains(f.file)) continue;
            std::set<FileId> sure;
            sureHeaders(f.file, first.dirs, sure);
            std::erase_if(roots, [&](FileId r) { return sure.contains(r); });
            covered.merge(sure);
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
    std::unordered_map<std::string, bool> isFile_;
    std::set<std::string> generated_;  // headers that steps of the build write
    std::vector<std::vector<tc::IncludeDir>> dirs_;
    std::vector<std::map<std::pair<std::string, std::string>, std::optional<FileId>>> resolved_;  // by include folders
    std::map<std::string, std::vector<Source>> byKey_;
};

}  // namespace

void chooseProjectPchs(ProjectModel& pm, const tc::Toolchain& tc, const std::set<std::string>& unsafe, ProjectPchState& state) {
    Chooser(pm, tc, unsafe, state).run();
}

}  // namespace cmakeplus::model
