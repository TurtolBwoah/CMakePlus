#include <windhover/fp/decls.hpp>

#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <unordered_map>
#include <utility>

namespace windhover::fp {

namespace {

bool wordStart(char c) {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u == '$' || u >= 0x80;
}
bool wordChar(char c) { return wordStart(c) || (c >= '0' && c <= '9'); }

template <class F>
void forEachWord(std::string_view text, F&& f) {
    for (std::size_t i = 0; i < text.size();) {
        if (!wordChar(text[i])) {
            ++i;
            continue;
        }
        const std::size_t from = i;
        while (i < text.size() && wordChar(text[i])) ++i;
        if (wordStart(text[from])) f(text.substr(from, i - from), i);
    }
}

// Calls `f(word, end)` for the words of `text` that are in `words`.
template <class F>
void forEachHit(std::string_view text, const Words& words, F&& f) {
    if (words.empty()) return;
    std::array<bool, 256 * 32> maybe{};  // by first character and length
    const auto slot = [](std::string_view w) { return static_cast<unsigned char>(w[0]) * std::size_t{32} + w.size() % 32; };
    for (const auto& w : words)
        if (!w.empty()) maybe[slot(w)] = true;
    forEachWord(text, [&](std::string_view w, std::size_t end) {
        if (maybe[slot(w)] && words.contains(w)) f(w, end);
    });
}

bool isUpperName(std::string_view s) {
    return s.size() > 1 && std::ranges::none_of(s, [](char c) { return c >= 'a' && c <= 'z'; });
}

bool oneOf(std::string_view s, std::initializer_list<std::string_view> list) { return std::ranges::find(list, s) != list.end(); }

bool isTypeWord(std::string_view s) {
    return oneOf(s, {"void", "bool", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "auto", "const", "volatile",
                     "wchar_t", "char8_t", "char16_t", "char32_t", "typename", "struct", "class", "enum", "union"});
}

bool isKeyword(std::string_view s) {
    return isTypeWord(s) || oneOf(s, {"inline", "static", "extern", "virtual", "explicit", "friend", "constexpr", "consteval", "constinit",
                                      "template", "operator", "noexcept", "export", "override", "final", "return", "decltype", "requires", "typedef",
                                      "using", "namespace", "public", "private", "protected", "sizeof", "alignas", "alignof", "mutable",
                                      "thread_local", "register", "default", "delete", "if", "else", "for", "while", "do", "switch",
                                      "case", "break", "continue", "goto", "try", "catch", "throw", "new", "this", "true", "false",
                                      "nullptr", "static_assert", "concept", "typeid", "co_return", "co_await", "co_yield", "asm",
                                      "__attribute__", "__declspec", "__extension__", "restrict", "__restrict", "__inline", "__inline__"});
}

// Whether a file is a module unit.
bool isModule(const std::vector<Token>& t) { return !t.empty() && (t[0].text == "module" || t[0].text == "export"); }

// Code that sits there whether somebody uses it or not, or names of its own making.
constexpr std::initializer_list<std::string_view> kUnusual{"constructor", "destructor", "__constructor__", "__destructor__", "used", "__used__",
                                                           "section", "__section__", "alias", "__alias__", "ifunc", "weakref", "retain",
                                                           "init_priority", "__init_priority__", "asm", "__asm", "__asm__", "__COUNTER__",
                                                           "allocate"};
constexpr std::initializer_list<std::string_view> kConstant{"constexpr", "consteval", "auto"};
constexpr std::initializer_list<std::string_view> kHiding{"always_inline", "__always_inline__", "__always_inline", "__forceinline",
                                                          "flatten", "__flatten__", "naked", "ifunc", "alias"};
constexpr std::initializer_list<std::string_view> kPositional{"__LINE__", "__COUNTER__", "__builtin_LINE", "__builtin_COLUMN", "source_location",
                                                              "__builtin_source_location", "__INCLUDE_LEVEL__"};

// Range-for, structured bindings and the start of a program use these without anybody writing them.
constexpr std::array kHidden{"begin", "end", "get", "main"};

class Parser {
public:
    explicit Parser(Header& h) : h_(h), t_(h.tokens) {}

    bool run() {
        const std::size_t n = t_.size();
        // Which tokens belong to preprocessor lines.
        directive_.resize(n);
        endif_.resize(n);
        for (std::size_t i = 0; i < n; ++i) directive_[i] = t_[i].first ? is(i, "#") : i > 0 && directive_[i - 1];
        std::vector<std::vector<std::size_t>> branches;  // of the open conditions: their #else and #elif
        for (std::size_t k = 0; k + 1 < n; ++k) {
            if (!directive_[k] || !t_[k].first) continue;
            const auto what = t_[k + 1].text;
            if (what.starts_with("if")) branches.emplace_back();
            else if (branches.empty()) continue;
            else if (what.starts_with("el")) branches.back().push_back(k);
            else if (what == "endif") {
                for (auto b : branches.back()) endif_[b] = k;
                branches.pop_back();
            }
        }
        std::size_t i = 0;
        while (i < n) {
            if (directive_[i]) {
                if (!directive(i)) return false;
                continue;
            }
            if (is(i, "}")) {
                if (scopes_.empty()) return false;
                scopes_.pop_back();
                add(Decl::Kind::Scope, i, i + 1);
                ++i;
                continue;
            }
            if (is(i, ";")) {
                add(Decl::Kind::Inert, i, i + 1);
                ++i;
                continue;
            }
            const std::size_t exported = is(i, "export") ? next(i) : i;
            if (is(exported, "namespace") || (is(exported, "inline") && is(next(exported), "namespace"))) {
                if (!openNamespace(i, exported)) return false;
                continue;
            }
            if (const std::size_t k = next(exported); (is(exported, "module") && (is(k, ";") || is(k, ":") || word(k))) ||
                                                      (is(exported, "import") && (is(k, "<") || is(k, ":") || isString(k) || word(k)))) {
                std::size_t end = exported;
                while (end < n && !is(end, ";")) end = next(end);
                if (end == n) return false;
                add(Decl::Kind::Fixed, i, end + 1);
                i = end + 1;
                continue;
            }
            if (exported != i && is(exported, "{")) {
                add(Decl::Kind::Fixed, i, exported + 1);
                scopes_.push_back("export");
                i = exported + 1;
                continue;
            }
            if (is(i, "extern") && isString(next(i)) && is(next(next(i)), "{")) {
                const std::size_t open = next(next(i));
                add(Decl::Kind::Fixed, i, open + 1);
                scopes_.push_back("extern");
                i = open + 1;
                continue;
            }
            if (!declaration(i) && !recover(i)) return false;
        }
        return scopes_.empty() && conditions_.empty();
    }

private:
    Header& h_;
    const std::vector<Token>& t_;
    std::vector<bool> directive_;
    std::vector<std::size_t> endif_;  // at an #else or #elif: where its condition ends
    std::vector<std::string> scopes_, conditions_;
    struct Opened {
        std::size_t decl, scopes;
    };
    std::vector<Opened> opened_;  // parallel to conditions_
    std::string attributeLine_;  // a macro alone on the line before

    [[nodiscard]] bool is(std::size_t i, std::string_view s) const { return i < t_.size() && t_[i].text == s; }
    [[nodiscard]] bool word(std::size_t i) const { return i < t_.size() && t_[i].word; }
    [[nodiscard]] bool isString(std::size_t i) const { return i < t_.size() && t_[i].text.ends_with('"'); }
    // The next token that is not on a preprocessor line. Of the branches of a
    // condition inside a declaration only the first one counts: each may open the same brace.
    [[nodiscard]] std::size_t next(std::size_t i) const {
        ++i;
        while (i < t_.size() && directive_[i]) i = std::max<std::size_t>(i + 1, endif_[i]);
        return std::min(i, t_.size());
    }

    // Whether the ':' at i starts a "::".
    [[nodiscard]] bool scopeAt(std::size_t i) const {
        return is(i, ":") && is(i + 1, ":") && t_[i + 1].line == t_[i].line && t_[i + 1].col == t_[i].col + 1;
    }

    // The bracket that closes the one at i.
    [[nodiscard]] std::optional<std::size_t> closing(std::size_t i) const {
        std::vector<char> open;
        for (; i < t_.size(); i = next(i)) {
            const char c = t_[i].text.size() == 1 ? t_[i].text[0] : ' ';
            if (c == '(' || c == '[' || c == '{') open.push_back(c);
            if (c == ')' || c == ']' || c == '}') {
                if (open.empty() || open.back() != (c == ')' ? '(' : c == ']' ? '[' : '{')) return std::nullopt;
                open.pop_back();
                if (open.empty()) return i;
            }
        }
        return std::nullopt;
    }
    // The token behind it.
    [[nodiscard]] std::optional<std::size_t> close(std::size_t i) const {
        const auto e = closing(i);
        return e ? std::optional(next(*e)) : std::nullopt;
    }
    // The same for the '<' at i.
    [[nodiscard]] std::optional<std::size_t> closeAngle(std::size_t i) const {
        int depth = 0;
        while (i < t_.size()) {
            if (is(i, "(") || is(i, "[") || is(i, "{")) {
                const auto e = close(i);
                if (!e) return std::nullopt;
                i = *e;
                continue;
            }
            if (is(i, ";") || is(i, "}") || is(i, ")")) return std::nullopt;
            if (is(i, "-") && is(i + 1, ">")) {
                i = next(i + 1);
                continue;
            }
            if (is(i, "<")) ++depth;
            if (is(i, ">") && --depth == 0) return next(i);
            i = next(i);
        }
        return std::nullopt;
    }

    [[nodiscard]] std::string context() const {
        std::string c;
        for (const auto& s : scopes_) c += s + "{";
        for (const auto& s : conditions_) c += s + "?";
        return c + attributeLine_;
    }

    Decl& add(Decl::Kind kind, std::size_t first, std::size_t last) {
        Decl d;
        d.kind = kind;
        d.first = first;
        d.last = last;
        d.context = context();
        attributeLine_.clear();
        h_.decls.push_back(std::move(d));
        return h_.decls.back();
    }

    std::string textOf(std::size_t from, std::size_t to) const {
        std::string s;
        for (; from < to; ++from) (s += t_[from].text) += ' ';
        return s;
    }

    bool directive(std::size_t& i) {
        const std::size_t from = i++;
        while (i < t_.size() && !t_[i].first) ++i;
        const std::string_view what = from + 1 < i ? t_[from + 1].text : std::string_view();
        if ((what == "define" || what == "undef") && from + 2 < i) {
            const auto line = attributeLine_;
            add(Decl::Kind::Named, from, i).names.emplace_back(t_[from + 2].text);
            attributeLine_ = line;
            return true;
        }
        if (what.starts_with("if")) {
            opened_.push_back({h_.decls.size(), scopes_.size()});
            add(Decl::Kind::Fixed, from, i);
            conditions_.push_back(textOf(from, i));
        } else if (what.starts_with("el")) {
            if (conditions_.empty()) return false;
            add(Decl::Kind::Fixed, from, i);
            conditions_.back() += textOf(from, i);
        } else if (what == "endif") {
            if (conditions_.empty()) return false;
            add(Decl::Kind::Fixed, from, i);
            conditions_.pop_back();
            opened_.pop_back();
        } else {
            add(Decl::Kind::Fixed, from, i);
        }
        return true;
    }

    bool openNamespace(std::size_t& i, std::size_t start) {
        const std::size_t from = i;
        i = start;
        std::string name;
        while (i < t_.size() && !is(i, "{") && !is(i, ";")) {
            if (is(i, "(") || is(i, "[")) {
                const auto e = close(i);
                if (!e) return false;
                i = *e;
                continue;
            }
            if (is(i, "=")) {  // namespace a = b::c;
                const std::size_t alias = i;
                while (i < t_.size() && !is(i, ";")) i = next(i);
                if (i == t_.size() || !word(alias - 1)) return false;
                add(Decl::Kind::Root, from, i + 1);
                ++i;
                return true;
            }
            (name += t_[i].text) += ' ';
            i = next(i);
        }
        if (!is(i, "{")) return false;
        // An unnamed or inline one, or one named by a macro, changes more than names.
        const bool plain = is(start, "namespace") && !name.empty() && !isUpperName(name.substr(0, name.find(' ')));
        auto& d = add(plain ? Decl::Kind::Scope : Decl::Kind::Fixed, from, i + 1);
        for (std::size_t k = next(from); k < i; k = next(k))
            if (word(k) && !isKeyword(t_[k].text)) d.names.emplace_back(t_[k].text);
        scopes_.push_back(name);
        ++i;
        return true;
    }

    struct Shape {
        std::size_t end = 0;       // after the last token
        bool function = false, definition = false, isInline = false, isTemplate = false, special = false, constant = false, hidden = false;
        bool odd = false;          // not understood
        std::string name, scope;
        std::optional<Body> body;
    };

    // From a member initializer list's ':' to the '{' of the body.
    [[nodiscard]] std::optional<std::size_t> skipInitializers(std::size_t i) const {
        i = next(i);
        while (i < t_.size()) {
            while (word(i) || is(i, ":") || is(i, "<") || is(i, ".")) {
                if (is(i, "<")) {
                    const auto e = closeAngle(i);
                    if (!e) return std::nullopt;
                    i = *e;
                } else {
                    i = next(i);
                }
            }
            if (!is(i, "(") && !is(i, "{")) return std::nullopt;
            const auto e = close(i);
            if (!e) return std::nullopt;
            i = *e;
            while (is(i, ".")) i = next(i);
            if (is(i, ",")) i = next(i);
            else if (is(i, "{")) return i;
            else return std::nullopt;
        }
        return std::nullopt;
    }

    // Whether the parentheses at i hold parameters, not the arguments of a variable's constructor.
    [[nodiscard]] bool parameters(std::size_t i) const {
        const auto e = close(i);
        if (!e) return false;
        std::size_t k = next(i);
        if (is(k, ")")) return true;
        std::size_t last = k;
        for (std::size_t j = k; j < *e; j = next(j)) last = is(j, ")") && next(j) == *e ? j : last;
        while (k < last) {
            bool type = false;
            std::size_t words = 0;
            for (; k < last && !is(k, ",");) {
                if (is(k, "(") || is(k, "{") || is(k, "[")) {
                    const auto c = close(k);
                    if (!c) return false;
                    k = *c;
                    continue;
                }
                if (is(k, "<")) {
                    const auto c = closeAngle(k);
                    if (!c) return false;
                    k = *c;
                    if (k < last && (word(k) || is(k, "&") || is(k, "*") || is(k, ".")) ) type = true;
                    continue;
                }
                if (is(k, "=")) {  // a default argument
                    while (k < last && !is(k, ",")) {
                        const auto c = is(k, "(") || is(k, "{") || is(k, "[") ? close(k) : std::optional(next(k));
                        if (!c) return false;
                        k = *c;
                    }
                    break;
                }
                if (word(k)) type |= isTypeWord(t_[k].text) || (++words > 1 && word(k - 1));
                if (is(k, "&") || is(k, "*")) type = true;
                if (is(k, ".") && is(next(k), ".")) type = true;
                k = next(k);
            }
            if (!type) return false;
            if (is(k, ",")) k = next(k);
        }
        return true;
    }

    // A function or variable declaration from i on, at namespace or (`cls` not
    // empty) class level.
    [[nodiscard]] std::optional<Shape> shape(std::size_t i, const std::string& cls) const {
        Shape s;
        std::size_t specifiers = 0;  // words before the name
        bool params = false, isOperator = false, initialized = false, trailing = false;
        std::size_t open = 0;
        while (i < t_.size()) {
            const std::string_view x = t_[i].text;
            if (x == ";") {
                s.end = i + 1;
                break;
            }
            if (x == "}") return std::nullopt;
            if (x == "template" && is(next(i), "<") && !params) {
                s.isTemplate = true;
                const auto e = closeAngle(next(i));
                if (!e) return std::nullopt;
                i = *e;
                continue;
            }
            if (x == "[") {
                const auto e = close(i);
                if (!e) return std::nullopt;
                for (std::size_t k = i; k < *e; ++k) s.odd |= oneOf(t_[k].text, kUnusual);
                i = *e;
                continue;
            }
            if (x == "=") {
                // `= default`, `= delete`, `= 0`, or a value.
                if (!params) initialized = true;
                else if (is(next(i), "default")) s.definition = s.hidden = true;
                while (i < t_.size() && !is(i, ";")) {
                    if (is(i, "}")) return std::nullopt;
                    const auto e = is(i, "(") || is(i, "{") || is(i, "[") ? close(i) : std::optional(next(i));
                    if (!e) return std::nullopt;
                    i = *e;
                }
                continue;
            }
            if (x == "operator" && !params) {
                isOperator = true;
                // The parentheses of `operator()` are not the parameters'.
                i = next(i);
                if (is(i, "(") && is(next(i), ")")) i = next(next(i));
                while (i < t_.size() && !is(i, "(") && !is(i, ";") && !is(i, "{")) i = next(i);
                continue;
            }
            if (scopeAt(i)) {
                i = next(i + 1);
                continue;
            }
            if (x == "<" && (!params || trailing)) {
                const auto e = closeAngle(i);
                if (!e) return std::nullopt;
                i = *e;
                continue;
            }
            if (x == "(") {
                const auto e = close(i);
                if (!e) return std::nullopt;
                const std::string_view before = i > 0 ? t_[i - 1].text : std::string_view();
                if (oneOf(before, {"decltype", "noexcept", "alignas", "__attribute__", "__declspec", "requires", "throw", "explicit"})) {
                    for (std::size_t k = i; k < *e; ++k) {
                        s.odd |= oneOf(t_[k].text, kUnusual);
                        s.hidden |= oneOf(t_[k].text, kHiding);
                    }
                    if (before == "decltype") ++specifiers;
                } else if (!params) {
                    open = i;
                    if (!isOperator) {
                        std::size_t k = i - 1;
                        if (i == 0) return std::nullopt;
                        if (is(k, ">")) {  // f<int>(...)
                            int depth = 0;
                            for (; k > 0; --k) {
                                if (is(k, ">")) ++depth;
                                if (is(k, "<") && --depth == 0) break;
                            }
                            if (k == 0) return std::nullopt;
                            --k;
                        }
                        if (!word(k) || isKeyword(t_[k].text)) {
                            s.odd = true;
                        } else {
                            s.name = t_[k].text;
                            if (isUpperName(s.name) && s.name.size() > 2) {
                                // MACRO(x) before a declaration, or a name made by a macro.
                                const auto after = t_[*e < t_.size() ? *e : i].text;
                                if ((word(*e) && !oneOf(after, {"const", "noexcept", "override", "final"})) || (after == "const" && word(next(*e)))) {
                                    s.name.clear();
                                    i = *e;
                                    continue;
                                }
                                s.odd = true;
                            }
                        }
                        if (k > 0 && is(k - 1, "~")) {
                            s.special = true;
                            --k;
                        }
                        if (k > 1 && is(k - 1, ":") && is(k - 2, ":")) qualifier(k - 2, s);
                    } else {
                        s.special = true;
                        // Foo<T>::operator=, before the word `operator`.
                        std::size_t k = i;
                        while (k > 0 && !is(k, "operator")) --k;
                        if (k > 1 && is(k - 1, ":") && is(k - 2, ":")) qualifier(k - 2, s);
                    }
                    if (!s.scope.empty() && s.scope == s.name) s.special = true;
                    if (!cls.empty() && s.name == cls) s.special = true;
                    params = true;
                }
                i = *e;
                continue;
            }
            if (params && x == ":") {
                const auto b = skipInitializers(i);
                if (!b) return std::nullopt;
                i = *b;
                continue;
            }
            if (x == "{") {
                const auto e = closing(i);
                if (!e) return std::nullopt;
                if (!params) {  // T x{...};
                    initialized = true;
                    i = next(*e);
                    continue;
                }
                s.definition = true;
                const std::size_t last = *e + 1;
                Body b;
                b.first = i;
                b.last = last;
                s.body = b;
                s.end = last;
                break;
            }
            if (word(i)) {
                if (oneOf(x, {"inline", "__inline", "__inline__", "constexpr", "consteval"})) s.isInline = true;
                if (oneOf(x, kHiding)) s.hidden = true;
                if (oneOf(x, kConstant) && !params) s.constant = true;
                if (oneOf(x, kUnusual)) s.odd = true;
                if (params && x == "try") return std::nullopt;
                if (!params && x != "inline" && x != "static" && x != "constexpr") ++specifiers;
            }
            if (params && x == "-" && is(i + 1, ">")) {
                i = next(i + 1);
                trailing = true;
                continue;
            }
            trailing |= params && x == "requires";
            i = next(i);
        }
        if (s.end == 0) return std::nullopt;
        s.function = params && !initialized;
        if (s.function && !s.definition && !parameters(open)) s.odd = true;
        // Only a macro's use, or a constructor, has no type before the name.
        if (s.function && !s.special && specifiers < 2) s.odd = true;
        return s;
    }

    // The class before the "::" whose first ':' is at k.
    void qualifier(std::size_t k, Shape& s) const {
        if (k == 0) return;
        --k;
        if (is(k, ">")) {
            int depth = 0;
            for (; k > 0; --k) {
                if (is(k, ">")) ++depth;
                if (is(k, "<") && --depth == 0) break;
            }
            if (k == 0) return;
            --k;
        }
        if (word(k)) s.scope = t_[k].text;
    }

    void finishBody(const Shape& s, Body& b, const std::string& cls) const {
        b.name = s.name;
        b.scope = !s.scope.empty() ? s.scope : cls;
        b.special = s.special;
        b.constant = s.constant;
        b.hidden = s.hidden || (s.special ? b.scope.empty() : s.odd || s.name.empty());
        for (std::size_t k = b.first; k < b.last; ++k) b.hidden |= directive_[k] && (is(k, "define") || is(k, "undef") || is(k, "include"));
    }

    // The function bodies between the braces of the class at [i, end).
    bool members(std::size_t i, std::size_t end, const std::string& cls, std::vector<Body>& bodies) const {
        while (i < end) {
            if (directive_[i]) {
                ++i;
                continue;
            }
            if (is(i, ";") || (word(i) && is(next(i), ":") && !is(next(next(i)), ":"))) {  // `public:`
                i = is(i, ";") ? next(i) : next(next(i));
                continue;
            }
            std::size_t k = i;
            if (is(k, "template") && is(next(k), "<")) {
                const auto e = closeAngle(next(k));
                if (!e) return false;
                k = *e;
            }
            if (is(k, "class") || is(k, "struct") || is(k, "union") || is(k, "enum")) {
                const bool isEnum = is(k, "enum");
                const auto c = classHead(k);
                if (c && c->open) {
                    const auto e = closing(c->open);
                    if (!e || *e > end) return false;
                    if (!isEnum && !members(c->open + 1, *e, c->name, bodies)) return false;
                    k = next(*e);
                    while (k < end && !is(k, ";")) k = next(k);
                    i = k;
                    continue;
                }
            }
            if (oneOf(t_[k].text, {"using", "typedef", "static_assert", "enum"})) {
                while (k < end && !is(k, ";")) {
                    const auto e = is(k, "(") || is(k, "{") ? close(k) : std::optional(next(k));
                    if (!e) return false;
                    k = *e;
                }
                i = k;
                continue;
            }
            const auto s = shape(i, cls);
            if (!s || s->end > end) return false;
            if (s->body) {
                Body b = *s->body;
                finishBody(*s, b, cls);
                for (std::size_t m = i; m < b.first; ++m)
                    if (t_[m].text == "friend") b.hidden |= s->special;
                bodies.push_back(std::move(b));
            }
            i = s->end;
        }
        return true;
    }

    // Preprocessor conditions cut the declaration at i in pieces: everything up to
    // where it and they end becomes one, from the outermost condition on.
    bool recover(std::size_t& i) {
        std::size_t depth = conditions_.size(), lowest = depth, k = i;
        int braces = 0;
        for (; k < t_.size(); ++k) {
            if (directive_[k]) {
                if (!t_[k].first || k + 1 == t_.size()) continue;
                if (t_[k + 1].text.starts_with("if")) ++depth;
                if (t_[k + 1].text == "endif") {
                    if (depth == 0) return false;
                    lowest = std::min(lowest, --depth);
                }
                continue;
            }
            if (is(k, "{")) ++braces;
            if (is(k, "}") && --braces < 0) return false;
            if (braces == 0 && depth == lowest && (is(k, ";") || (is(k, "}") && !is(next(k), ";")))) break;
        }
        if (k == t_.size()) return false;
        std::size_t from = i;
        if (lowest < conditions_.size()) {
            const auto o = opened_[lowest];
            if (o.scopes != scopes_.size()) return false;
            from = h_.decls[o.decl].first;
            h_.decls.resize(o.decl);
            conditions_.resize(lowest);
            opened_.resize(lowest);
        }
        i = k + 1;
        add(Decl::Kind::Root, from, i);
        return true;
    }

    struct Class {
        std::string name;
        std::size_t open = 0;  // its '{'; 0 in a forward declaration
        std::size_t at = 0;    // the token that ended the head
        std::vector<std::string> names;
        bool odd = false;
    };
    // The head of the class, struct, union or enum at i.
    [[nodiscard]] std::optional<Class> classHead(std::size_t i) const {
        Class c;
        std::size_t plain = 0;
        i = next(i);
        if (is(i, "class") || is(i, "struct")) i = next(i);  // enum class
        while (i < t_.size()) {
            if (is(i, "{") || is(i, ";")) {
                if (is(i, "{")) c.open = i;
                c.at = i;
                break;
            }
            if (is(i, "[") || is(i, "(")) {
                if (is(i, "(") && !(i > 0 && word(i - 1) && (isUpperName(t_[i - 1].text) || oneOf(t_[i - 1].text, {"alignas", "__attribute__", "__declspec"}))))
                    return std::nullopt;
                const auto e = close(i);
                if (!e) return std::nullopt;
                for (std::size_t k = i; k < *e; ++k) c.odd |= oneOf(t_[k].text, kUnusual);
                if (is(i, "(") && plain && isUpperName(t_[i - 1].text)) c.names.pop_back(), --plain;
                i = *e;
                continue;
            }
            if (is(i, "<")) {
                const auto e = closeAngle(i);
                if (!e) return std::nullopt;
                i = *e;
                continue;
            }
            if (is(i, ":")) {
                if (scopeAt(i)) {
                    i = next(next(i));
                    continue;
                }
                // Base classes, or an enum's type.
                while (i < t_.size() && !is(i, "{") && !is(i, ";")) {
                    const auto e = is(i, "(") ? close(i) : is(i, "<") ? closeAngle(i) : std::optional(next(i));
                    if (!e) return std::nullopt;
                    i = *e;
                }
                continue;
            }
            if (!word(i)) return std::nullopt;
            if (!is(i, "final") && !isKeyword(t_[i].text)) {
                c.names.emplace_back(t_[i].text);
                ++plain;
            }
            i = next(i);
        }
        if (c.at == 0 || c.names.empty()) return std::nullopt;
        c.name = c.names.back();
        // `struct stat buf;` declares a variable; a macro before the name does not.
        if (!c.open)
            for (std::size_t k = 0; k + 1 < c.names.size(); ++k) c.odd |= !isUpperName(c.names[k]);
        return c;
    }

    bool declaration(std::size_t& i) {
        std::size_t k = is(i, "export") ? next(i) : i;
        if (!declaration(i, k)) return false;
        i = k;
        return true;
    }
    // Its tokens start at `from`; `i`: after an `export`, in the end after the declaration.
    bool declaration(const std::size_t from, std::size_t& i) {
        // A macro alone on its line.
        if (word(i) && isUpperName(t_[i].text) && t_[i].first) {
            std::size_t e = i + 1;
            if (is(e, "(")) {
                const auto c = close(e);
                if (!c) return false;
                e = *c;
            }
            if (e < t_.size() && t_[e].first && !is(e, "(") && !is(e, "{")) {
                const auto name = t_[i].text;
                add(Decl::Kind::Root, from, e);
                // It may belong to the declaration below, but not the likes of ABSL_NAMESPACE_BEGIN.
                if (!name.contains("NAMESPACE") && !name.ends_with("_BEGIN") && !name.ends_with("_END") && !name.starts_with("BEGIN_") &&
                    !name.starts_with("END_"))
                    attributeLine_ = textOf(from, e);
                i = e;
                return true;
            }
        }
        const auto toSemicolon = [&](std::size_t k) -> std::optional<std::size_t> {
            while (k < t_.size() && !is(k, ";")) {
                if (is(k, "}")) return std::nullopt;
                const auto e = is(k, "(") || is(k, "{") || is(k, "[") ? close(k) : std::optional(next(k));
                if (!e) return std::nullopt;
                k = *e;
            }
            return k < t_.size() ? std::optional(k + 1) : std::nullopt;
        };
        const auto finish = [&](std::size_t end, Decl::Kind kind, std::vector<std::string> names = {}, std::vector<Body> bodies = {}) {
            // What a preprocessor line inside does reaches further.
            for (std::size_t k = from; k < end; ++k) {
                if (!directive_[k] || !t_[k].first) continue;
                if (is(k + 1, "define")) names.emplace_back(t_[k + 2].text);
                if (is(k + 1, "include") || is(k + 1, "undef") || is(k + 1, "pragma")) kind = Decl::Kind::Root;
            }
            Decl& d = add(kind, from, end);
            d.names = std::move(names);
            d.bodies = std::move(bodies);
            i = end;
        };
        // Conditions that are opened inside have to be closed there.
        const auto balanced = [&](std::size_t end) {
            int depth = 0;
            for (std::size_t k = from; k < end; ++k)
                if (directive_[k] && t_[k].first) {
                    if (t_[k + 1].text.starts_with("if")) ++depth;
                    if (t_[k + 1].text.starts_with("el") && depth == 0) return false;
                    if (is(k + 1, "endif") && --depth < 0) return false;
                }
            return depth == 0;
        };

        if (is(i, "static_assert") || is(i, "_Static_assert") || is(i, "using") || is(i, "typedef")) {
            const auto e = toSemicolon(i);
            if (!e || !balanced(*e)) return false;
            if (is(i, "using")) {
                // `using a::b;` and `using namespace a;` leave a trace in debug info.
                if (word(next(i)) && is(next(next(i)), "=")) finish(*e, Decl::Kind::Named, {std::string(t_[next(i)].text)});
                else finish(*e, Decl::Kind::Root);
            } else if (is(i, "typedef")) {
                std::vector<std::string> names;
                bool plain = true;
                for (std::size_t k = i; k < *e; ++k) plain &= !is(k, "(") && !is(k, "[") && !is(k, "{");
                if (plain && word(*e - 2)) names.emplace_back(t_[*e - 2].text);
                finish(*e, names.empty() ? Decl::Kind::Root : Decl::Kind::Named, names);
            } else {
                finish(*e, Decl::Kind::Inert);
            }
            return true;
        }

        if (is(i, "extern") && is(next(i), "template")) {  // its users do not make their own copies
            const std::size_t what = next(next(i));
            const auto e = toSemicolon(i);
            if (!e || !balanced(*e)) return false;
            std::string name;
            if (is(what, "class") || is(what, "struct")) {
                if (const auto c = classHead(what)) name = c->name;
            } else if (const auto s = shape(what, {}); s && s->function && s->scope.empty() && !s->special) {
                name = s->name;
            }
            finish(*e, name.empty() ? Decl::Kind::Root : Decl::Kind::Named, {name});
            return true;
        }
        std::size_t k = i;
        bool isTemplate = false;
        while (is(k, "template")) {
            if (!is(next(k), "<")) {  // an explicit instantiation
                const auto e = toSemicolon(k);
                if (!e) return false;
                finish(*e, Decl::Kind::Root);
                return true;
            }
            const auto e = closeAngle(next(k));
            if (!e) return false;
            k = *e;
            isTemplate = true;
        }
        if (isTemplate && is(k, "using") && word(next(k))) {
            const auto e = toSemicolon(k);
            if (!e || !balanced(*e)) return false;
            finish(*e, Decl::Kind::Named, {std::string(t_[next(k)].text)});
            return true;
        }
        if (isTemplate && is(k, "requires")) {
            // Up to the declaration behind it: `requires (...)`, or a concept.
            std::size_t r = next(k);
            if (is(r, "(")) {
                if (const auto e = close(r)) r = *e;
            } else {
                while (word(r) || is(r, ":")) r = next(r);
                if (is(r, "<"))
                    if (const auto e = closeAngle(r)) r = *e;
            }
            k = is(r, "&") || is(r, "|") ? k : r;
        }
        if (isTemplate && is(k, "concept") && word(next(k))) {
            const auto e = toSemicolon(k);
            if (!e || !balanced(*e)) return false;
            finish(*e, Decl::Kind::Named, {std::string(t_[next(k)].text)});
            return true;
        }
        if (is(k, "class") || is(k, "struct") || is(k, "union") || is(k, "enum")) {
            if (const auto c = classHead(k)) {
                std::vector<std::string> names;
                if (c->names.size() == 1) names = c->names;
                else
                    for (const auto& n : c->names)
                        if (n == c->name || !isUpperName(n)) names.push_back(n);
                if (!c->open) {
                    if (!balanced(c->at + 1)) return false;
                    finish(c->at + 1, c->odd ? Decl::Kind::Root : Decl::Kind::Named, names);
                    return true;
                }
                const auto e = closing(c->open);
                if (!e) return false;
                std::size_t end = next(*e);
                bool odd = c->odd;
                while (end < t_.size() && !is(end, ";")) {  // attributes, or variables of this type
                    odd |= !(word(end) && isUpperName(t_[end].text));
                    end = next(end);
                }
                if (end == t_.size()) return false;
                ++end;
                if (!balanced(end)) return false;
                std::vector<Body> bodies;
                if (is(k, "enum")) {
                    for (std::size_t m = c->open; m < *e; ++m)
                        if (word(m)) names.emplace_back(t_[m].text);
                } else if (!members(c->open + 1, *e, c->name, bodies)) {
                    bodies.clear();
                }
                finish(end, odd ? Decl::Kind::Root : Decl::Kind::Named, names, bodies);
                return true;
            }
            if (is(k, "enum")) {  // enum { a, b };
                std::size_t o = next(k);
                while (o < t_.size() && !is(o, "{") && !is(o, ";")) o = next(o);
                const auto e = is(o, "{") ? close(o) : std::nullopt;
                if (!e || !is(*e, ";") || !balanced(*e + 1)) return false;
                std::vector<std::string> names;
                for (std::size_t m = o; m < *e; ++m)
                    if (word(m)) names.emplace_back(t_[m].text);
                finish(*e + 1, Decl::Kind::Named, names);
                return true;
            }
        }

        const auto s = shape(i, {});
        if (!s || !balanced(s->end)) return false;
        if (s->function) {
            std::vector<std::string> names;
            if (!s->special) names.push_back(s->name);
            if (!s->scope.empty()) names.push_back(s->scope);
            const bool understood = !s->odd && !names.empty() && (!s->special || !s->scope.empty());
            // One that is not inline is in every object that reads it (unless
            // the class says inline): only its body can be told apart. In a
            // module it is in the interface's own object alone.
            const bool known = understood && (s->isInline || s->isTemplate || !s->definition || isModule(t_));
            std::vector<Body> bodies;
            if (s->body && understood) {
                bodies.push_back(*s->body);
                finishBody(*s, bodies.back(), {});
                bodies.back().emitted = !known;
            }
            finish(s->end, known ? Decl::Kind::Named : Decl::Kind::Root, names, bodies);
            return true;
        }
        // Variables: constants that only their users see, or `extern`.
        std::string name;
        bool constant = false, value = false;
        for (std::size_t m = i; m < s->end; m = next(m)) {
            if (is(m, "template") && is(next(m), "<")) {
                m = *closeAngle(next(m));
                constant = true;
            }
            constant |= is(m, "constexpr");
            if (is(m, "<")) {
                const auto e = closeAngle(m);
                if (!e) break;
                m = *e;
            }
            if (is(m, "=") || is(m, "{") || is(m, "[") || is(m, ";")) {
                value = !is(m, ";");
                break;
            }
            if (word(m)) name = t_[m].text;
        }
        const bool declared = is(i, "extern") && word(next(i)) && !value;
        finish(s->end, !s->odd && !name.empty() && !isKeyword(name) && (constant || declared || isModule(t_)) ? Decl::Kind::Named : Decl::Kind::Root, {name});
        return true;
    }
};

// The text of a declaration, without the bodies when asked.
std::string keyOf(const Header& h, const Decl& d, bool withBodies) {
    std::string k = d.context;
    k += static_cast<char>('0' + static_cast<int>(d.kind));
    auto body = d.bodies.begin();
    for (std::size_t i = d.first; i < d.last; ++i) {
        while (body != d.bodies.end() && body->last <= i) ++body;
        if (!withBodies && body != d.bodies.end() && i >= body->first) continue;
        k += h.tokens[i].first ? '\n' : ' ';
        k += h.tokens[i].text;
    }
    return k;
}

}  // namespace

std::optional<Header> parseHeader(std::string_view text) {
    auto tokens = tokenize(text);
    if (!tokens) return std::nullopt;
    Header h;
    h.tokens = std::move(*tokens);
    if (!Parser(h).run()) return std::nullopt;
    return h;
}

bool guarded(const Header& h) {
    const auto& t = h.tokens;
    if (isModule(t)) return true;  // imported, not included
    if (t.size() < 6) return false;
    for (std::size_t i = 0; i + 2 < t.size() && i < 60; ++i)
        if (t[i].first && t[i].text == "#" && t[i + 1].text == "pragma" && t[i + 2].text == "once") return true;
    if (t[0].text != "#") return false;
    std::size_t i = 1;
    std::string_view name;
    if (t[i].text == "ifndef") {
        name = t[i + 1].text;
    } else if (t[i].text == "if") {  // #if !defined(NAME)
        for (++i; i < t.size() && !t[i].first; ++i)
            if (t[i].word && t[i].text != "defined") name = t[i].text;
    }
    for (++i; i < t.size() && !t[i].first; ++i) {}
    return !name.empty() && i + 2 < t.size() && t[i].text == "#" && t[i + 1].text == "define" && t[i + 2].text == name;
}

bool saysAny(std::string_view text, const Words& words) {
    bool hit = false;
    forEachHit(text, words, [&](std::string_view, std::size_t) { hit = true; });
    return hit;
}

bool usesAny(std::string_view text, const Words& words) {
    if (!saysAny(text, words)) return false;
    const auto tokens = tokenize(text);
    return !tokens || std::ranges::any_of(*tokens, [&](const Token& t) { return t.word ? words.contains(t.text) : t.text.size() > 2 && saysAny(t.text, words); });
}

void wordsIn(std::string_view text, const Words& words, Words& found) {
    forEachHit(text, words, [&](std::string_view w, std::size_t) {
        if (!found.contains(w)) found.emplace(w);
    });
}

void Macros::read(std::string_view text) {
    for (std::size_t at = text.find('#'); at != std::string_view::npos; at = text.find('#', at + 1)) {
        std::size_t i = at + 1;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (!text.substr(i).starts_with("define")) continue;
        i += 6;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        std::size_t end = i;
        while (end < text.size() && wordChar(text[end])) ++end;
        Text m;
        m.name = text.substr(i, end - i);
        if (m.name.empty()) continue;
        std::size_t stop = end;
        while (stop < text.size() && text[stop] != '\n') {
            if (text[stop] == '\\') stop = std::min(text.find('\n', stop), text.size() - 1);
            ++stop;
        }
        at = stop - 1;
        if (assertsOff && m.name == "assert") continue;
        std::string_view body = text.substr(end, stop - end);
        std::vector<std::string_view> parameters{"__VA_ARGS__", "__VA_OPT__"};
        if (body.starts_with('(')) {
            const auto close = std::min(body.find(')'), body.size() - 1);
            forEachWord(body.substr(0, close), [&](std::string_view w, std::size_t) { parameters.push_back(w); });
            body.remove_prefix(close + 1);
        }
        forEachWord(body, [&](std::string_view w, std::size_t) { m.words.emplace_back(w); });
        const auto space = [&](std::size_t k) { return body[k] == ' ' || body[k] == '\t' || body[k] == '\\' || body[k] == '\n' || body[k] == '\r'; };
        for (std::size_t p = body.find("##"); p != std::string_view::npos;) {
            std::vector<Piece> chain;
            const auto piece = [&](std::size_t from, std::size_t to) {
                const auto w = body.substr(from, to - from);
                // What is not a word (a parenthesis: the end of another macro's use) can be anything.
                chain.push_back({std::string(w), w.empty() || std::ranges::find(parameters, w) != parameters.end()});
            };
            std::size_t a = p;
            while (a > 0 && space(a - 1)) --a;
            std::size_t from = a;
            while (from > 0 && wordChar(body[from - 1])) --from;
            piece(from, a);
            while (true) {
                std::size_t b = p + 2;
                while (b < body.size() && space(b)) ++b;
                std::size_t to = b;
                while (to < body.size() && wordChar(body[to])) ++to;
                piece(b, to);
                std::size_t next = to;
                while (next < body.size() && space(next)) ++next;
                p = body.find("##", p + 2);
                if (p == std::string_view::npos || p != next) break;
            }
            m.chains.push_back(std::move(chain));
        }
        const auto any = [&](std::initializer_list<std::string_view> list) {
            return std::ranges::any_of(m.words, [&](const std::string& w) { return oneOf(w, list); });
        };
        if (any(kPositional)) {
            positional.insert(m.name);
            positionalValue.insert(m.name);
        }
        // Pragmas other than those about warnings.
        const bool pragma = (body.contains("_Pragma") || body.contains("__pragma")) && !body.contains("diagnostic") && !body.contains("warning") &&
                            !body.contains("unsafe_buffer_usage");
        if (any(kUnusual) || pragma) unusual.insert(m.name);
        if (any(kHiding)) hiding.insert(m.name);
        if (any(kConstant)) constant.insert(m.name);
        if (!m.chains.empty()) pasting_.insert(m.name);
        text_.push_back(std::move(m));
        if (at + 1 >= text.size()) break;
    }
}

void Macros::merge(Macros&& other) {
    positional.merge(other.positional);
    positionalValue.merge(other.positionalValue);
    unusual.merge(other.unusual);
    hiding.merge(other.hiding);
    constant.merge(other.constant);
    pasting_.merge(other.pasting_);
    std::ranges::move(other.text_, std::back_inserter(text_));
}

void Macros::close() {
    // Who uses a macro does what it does. (Only the value of assert() does not depend on the line.)
    positionalValue.erase("assert");
    std::unordered_map<std::string_view, bool> names;
    for (const auto& m : text_) names.emplace(m.name, true);
    for (const auto& m : text_)
        for (const auto& w : m.words)
            if (w != m.name && names.contains(w)) users_[w].push_back(m.name);
    for (Words* set : {&positional, &positionalValue, &unusual, &hiding, &constant, &pasting_}) {
        std::vector<std::string> todo(set->begin(), set->end());
        while (!todo.empty()) {
            const std::string n = std::move(todo.back());
            todo.pop_back();
            if (const auto it = users_.find(n); it != users_.end())
                for (const auto& u : it->second)
                    if (!(set == &positionalValue && u == "assert") && set->insert(u).second) todo.push_back(u);
        }
    }
}

void Macros::readUses(std::string_view text, Uses& found) const {
    forEachHit(text, pasting_, [&](std::string_view name, std::size_t end) {
        while (end < text.size() && (text[end] == ' ' || text[end] == '\n')) ++end;
        if (end >= text.size() || text[end] != '(') return;
        std::size_t stop = end;
        for (int depth = 0; stop < text.size(); ++stop) {
            if (text[stop] == '(') ++depth;
            if (text[stop] == ')' && --depth == 0) break;
        }
        auto it = found.find(name);
        if (it == found.end()) it = found.emplace(name, Words{}).first;
        char before = '(';
        for (std::size_t i = end + 1; i <= stop && i < text.size();) {
            if (!wordChar(text[i])) {
                if ((text[i] == ',' || text[i] == ')') && (before == '(' || before == ',')) it->second.emplace();  // an empty argument
                if (text[i] != ' ' && text[i] != '\n' && text[i] != '\t' && text[i] != '\\') before = text[i];
                ++i;
                continue;
            }
            before = 'w';
            const std::size_t from = i;
            while (i < stop && wordChar(text[i])) ++i;
            if (const auto w = text.substr(from, i - from); !it->second.contains(w)) it->second.emplace(w);
        }
    });
}

void Macros::addUses(const Uses& uses) {
    for (const auto& [name, words] : uses) given_[name].insert(words.begin(), words.end());
    // A macro hands on what it was given; and a word that is a macro stands for its text.
    std::unordered_map<std::string_view, std::vector<const Text*>> texts;
    for (const auto& m : text_) texts[m.name].push_back(&m);
    for (bool again = true; again;) {
        again = false;
        for (const auto& name : pasting_) {
            auto& words = given_[name];
            const auto before = words.size();
            if (const auto u = users_.find(name); u != users_.end())
                for (const auto& user : u->second)
                    if (const auto g = given_.find(user); g != given_.end() && user != name) words.insert(g->second.begin(), g->second.end());
            const std::vector<std::string> known(words.begin(), words.end());
            for (const auto& w : known)
                if (const auto t = texts.find(w); t != texts.end())
                    for (const auto* m : t->second) words.insert(m->words.begin(), m->words.end());
            again |= words.size() != before;
        }
    }
}

bool Macros::pasted(std::string_view name, int depth, Words* makers) const {
    if (depth > 3) return true;
    bool any = false;
    for (const auto& m : text_) {
        if (m.chains.empty()) continue;
        const auto given = given_.find(m.name);
        if (given == given_.end()) continue;
        for (const auto& chain : m.chains) {
            std::vector<bool> reach(name.size() + 1);  // the first characters that the pieces so far can make
            reach[0] = true;
            for (const auto& p : chain) {
                std::vector<bool> then(name.size() + 1);
                for (std::size_t i = 0; i <= name.size(); ++i) {
                    if (!reach[i]) continue;
                    if (!p.parameter) {
                        if (name.substr(i).starts_with(p.text)) then[i + p.text.size()] = true;
                        continue;
                    }
                    then[i] = then[i] || p.text.empty() || given->second.contains(std::string_view());
                    for (std::size_t j = i + 1; j <= name.size(); ++j) {
                        const auto s = name.substr(i, j - i);
                        then[j] = then[j] || given->second.contains(s) || std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; }) ||
                                  (s.size() < name.size() && std::ranges::any_of(given->second, [&](const auto& w) { return pasting_.contains(w) && w != m.name; }) &&
                                   pasted(s, depth + 1, nullptr));
                    }
                }
                reach = std::move(then);
            }
            if (reach[name.size()]) {
                // Not from one piece alone: that is a use that is written out.
                if (std::ranges::none_of(chain, [&](const auto& p) { return p.parameter; }) || !given->second.contains(name)) {
                    if (!makers) return true;
                    makers->insert(m.name);
                    any = true;
                }
            }
        }
    }
    return any;
}

HeaderEdit compareHeaders(const Header& before, const Header& after, const Macros& macros) {
    HeaderEdit e;
    if (!guarded(before) || !guarded(after)) {
        e.everything = "it has no include guard";
        return e;
    }
    std::vector<std::string> a, b;
    for (const auto& d : before.decls) a.push_back(keyOf(before, d, true));
    for (const auto& d : after.decls) b.push_back(keyOf(after, d, true));
    // The declarations both have, in order.
    std::size_t head = 0, tail = 0;
    while (head < a.size() && head < b.size() && a[head] == b[head]) ++head;
    while (tail < a.size() - head && tail < b.size() - head && a[a.size() - 1 - tail] == b[b.size() - 1 - tail]) ++tail;
    const std::size_t n = a.size() - head - tail, m = b.size() - head - tail;
    if (n * m > 4'000'000) {
        e.everything = "too much of it changed";
        return e;
    }
    std::vector<std::pair<std::size_t, std::size_t>> same;
    for (std::size_t i = 0; i < head; ++i) same.emplace_back(i, i);
    std::vector<std::uint32_t> longest((n + 1) * (m + 1));
    const auto at = [&](std::size_t i, std::size_t j) -> std::uint32_t& { return longest[i * (m + 1) + j]; };
    for (std::size_t i = n; i-- > 0;)
        for (std::size_t j = m; j-- > 0;)
            at(i, j) = a[head + i] == b[head + j] ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
    for (std::size_t i = 0, j = 0; i < n && j < m;) {
        if (a[head + i] == b[head + j]) same.emplace_back(head + i++, head + j++);
        else if (at(i + 1, j) >= at(i, j + 1)) ++i;
        else ++j;
    }
    for (std::size_t i = tail; i-- > 0;) same.emplace_back(a.size() - 1 - i, b.size() - 1 - i);

    e.lines.resize(before.tokens.empty() ? 1 : before.tokens.back().line + 2);
    std::vector<bool> broken(e.lines.size());
    const auto map = [&](std::size_t i, std::size_t j) {
        const auto &x = before.tokens[i], &y = after.tokens[j];
        if (x.col != y.col || (e.lines[x.line] != 0 && e.lines[x.line] != y.line)) broken[x.line] = true;
        e.lines[x.line] = y.line;
    };
    const auto says = [&](const Header& h, std::size_t from, std::size_t to, const Words& words, std::initializer_list<std::string_view> plain) {
        for (std::size_t i = from; i < to; ++i)
            if (h.tokens[i].word && (words.contains(h.tokens[i].text) || oneOf(h.tokens[i].text, plain))) return true;
        return false;
    };
    const auto whole = [&](const Header& h, const Decl& d, const char* what) {
        if (d.kind == Decl::Kind::Inert) return;
        if (d.kind == Decl::Kind::Scope) {
            // One more part of a namespace that is there anyway changes nothing.
            const Header& other = &h == &before ? after : before;
            if (std::ranges::none_of(other.decls, [&](const Decl& o) {
                    return o.kind == Decl::Kind::Scope && o.names == d.names && o.context == d.context;
                }))
                e.names.insert(d.names.begin(), d.names.end());
            return;
        }
        if (d.kind == Decl::Kind::Fixed && d.last - d.first == 3 && h.tokens[d.first + 1].text == "include") {
            e.includes.emplace_back(h.tokens[d.first + 2].text);
            return;
        }
        if (d.kind == Decl::Kind::Fixed && d.last - d.first > 1) {
            // What stands under a condition has it in its context.
            const auto word = h.tokens[d.first + 1].text;
            if (word.starts_with("if") || word.starts_with("el") || word == "endif" || word == "error" || word == "warning") return;
        }
        if (d.kind != Decl::Kind::Named) e.everything = std::string(what) + ": " + [&] {
            std::string s;
            for (std::size_t i = d.first; i < std::min(d.last, d.first + 12); ++i) (s += h.tokens[i].text) += ' ';
            return s;
        }();
        const bool define = h.tokens[d.first].text == "#";
        for (std::size_t i = d.first; !define && i < d.last; ++i)
            if (h.tokens[i].word && (h.tokens[i].text == "__COUNTER__" || macros.unusual.contains(h.tokens[i].text)))
                e.everything = "a declaration with " + std::string(h.tokens[i].text) + " changed";
        e.names.insert(d.names.begin(), d.names.end());
    };
    // `onlyMoved`: its text is the same, but it uses its line number.
    const auto bodyChanged = [&](const Header& h, const Decl& d, const Body& b, bool onlyMoved) {
        Body copy = b;
        std::size_t head = b.first;  // of the function: up to the end of the declaration before it
        while (head > d.first && !oneOf(h.tokens[head - 1].text, {";", "}", "{"})) --head;
        copy.hidden |= says(h, head, b.first, macros.hiding, {}) || says(h, head, b.last, macros.unusual, {"__COUNTER__"});
        copy.constant |= says(h, head, b.first, macros.constant, {});
        if (onlyMoved && !says(h, b.first, b.last, macros.positionalValue, kPositional)) copy.constant = false;
        e.bodies.push_back(std::move(copy));
    };
    const auto addWords = [&](std::size_t from, std::size_t to) {
        const auto& t = after.tokens;
        const auto name = [&](std::size_t j) { return t[j].word && !isKeyword(t[j].text); };
        // Not what the text declares itself (`int size,` or `Box box;`), nor
        // members: who sees the class sees those.
        Words own;
        for (std::size_t j = from + 1; j + 1 < to; ++j)
            if (name(j) && t[j - 1].word && (name(j - 1) || isTypeWord(t[j - 1].text)) && oneOf(t[j + 1].text, {"=", ";", ",", ")", "{", "(", "[", ":"}))
                own.emplace(t[j].text);
        for (std::size_t j = from; j < to; ++j)
            if (name(j) && !own.contains(t[j].text) && !(j > from && t[j - 1].text == ".") &&
                !(j > from + 1 && t[j - 1].text == ">" && t[j - 2].text == "-"))
                e.added.emplace(t[j].text);
    };
    // Two declarations with the same text outside the bodies.
    const auto align = [&](const Decl& x, const Decl& y, bool equal) {
        std::size_t i = x.first, j = y.first;
        const auto run = [&](std::size_t to) {
            for (; i < to; ++i, ++j) {
                map(i, j);
            }
        };
        const bool define = before.tokens[x.first].text == "#";
        const auto moved = [&](std::size_t from, std::size_t to, std::size_t shift) {
            // A use of __LINE__ that is on another line now is another text.
            for (std::size_t k = from; k < to; ++k)
                if (const auto& t = before.tokens[k]; t.word && t.line != after.tokens[k - from + shift].line &&
                                                      (macros.positional.contains(t.text) || oneOf(t.text, kPositional)))
                    return true;
            return false;
        };
        bool frame = false;
        for (std::size_t k = 0; k < x.bodies.size(); ++k) {
            const auto &p = x.bodies[k], &q = y.bodies[k];
            frame |= moved(i, p.first, j);
            run(p.first);
            const std::size_t len = p.last - p.first;
            const bool same = equal || (q.last - q.first == len && std::equal(before.tokens.begin() + static_cast<std::ptrdiff_t>(p.first), before.tokens.begin() + static_cast<std::ptrdiff_t>(p.last),
                                                                   after.tokens.begin() + static_cast<std::ptrdiff_t>(q.first), [](const Token& s, const Token& t) { return s.text == t.text && s.first == t.first; }));
            if (!same) {
                e.tokensChanged = true;
                addWords(q.first, q.last);
            }
            if (!same || moved(p.first, p.last, q.first)) bodyChanged(after, y, q, same);
            if (same) run(p.last);
            i = p.last;
            j = q.last;
        }
        frame |= moved(i, x.last, j);
        run(x.last);
        if (frame && !define) whole(after, y, "a line number is used in");
    };

    std::size_t i = 0, j = 0;
    same.emplace_back(a.size(), b.size());
    for (const auto& [si, sj] : same) {
        // In the gap: declarations of which only bodies changed, then the rest.
        std::size_t from = j;
        for (; i < si; ++i) {
            const auto& x = before.decls[i];
            std::size_t k = from;
            if (!x.bodies.empty()) {
                const auto key = keyOf(before, x, false);
                while (k < sj && (after.decls[k].bodies.size() != x.bodies.size() || keyOf(after, after.decls[k], false) != key)) ++k;
            } else {
                k = sj;
            }
            if (k < sj) {
                for (; from < k; ++from) {
                    e.tokensChanged = true;
                    whole(after, after.decls[from], "new");
                    addWords(after.decls[from].first, after.decls[from].last);
                }
                align(x, after.decls[k], false);
                from = k + 1;
            } else {
                e.tokensChanged = true;
                whole(before, x, "gone or changed");
            }
        }
        for (; from < sj; ++from) {
            e.tokensChanged = true;
            whole(after, after.decls[from], "new");
            addWords(after.decls[from].first, after.decls[from].last);
        }
        if (si < a.size()) align(before.decls[si], after.decls[sj], true);
        i = si + 1;
        j = sj + 1;
    }
    for (std::size_t l = 0; l < broken.size(); ++l)
        if (broken[l]) e.lines[l] = 0;
    for (const auto* w : kHidden)
        if (e.names.contains(w)) e.everything = std::string("the name ") + w + " is used without being written";
    e.names.erase("");
    return e;
}

bool spread(const Header& h, Words& names, bool& root) {
    bool grew = false;
    for (bool again = true; again;) {
        again = false;
        for (const auto& d : h.decls) {
            if (d.kind == Decl::Kind::Inert || d.kind == Decl::Kind::Scope) continue;
            if (d.kind == Decl::Kind::Named && std::ranges::all_of(d.names, [&](const auto& n) { return names.contains(n); })) continue;
            bool uses = false;
            for (std::size_t i = d.first; i < d.last && !uses; ++i) uses = h.tokens[i].word && names.contains(h.tokens[i].text);
            if (!uses) continue;
            if (d.kind != Decl::Kind::Named) {
                root = true;
                continue;
            }
            for (const auto& n : d.names) again |= names.insert(n).second;
            for (const auto* w : kHidden) root |= std::ranges::find(d.names, w) != d.names.end();
        }
        grew |= again;
    }
    return grew;
}

}  // namespace windhover::fp
