// Lexer and recursive-descent parser of windhover.build scripts
// (docs/guide/scripting.md describes the language).
#include "script_ast.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <span>
#include <utility>

namespace windhover::manifest::script {

namespace {

// Limits that keep the recursion of the parser, the interpreter and the
// destructors within the stack, whatever the input.
constexpr int kMaxNesting = 100;
constexpr std::size_t kMaxChain = 200;

enum class Tok : std::uint8_t { End, Int, Str, Word, Punct };

struct Token;
struct Piece {
    std::string text;
    std::vector<Token> tokens;  // ${...}: ends with an End token; empty for plain text
};

struct Token {
    Tok kind = Tok::End;
    Pos pos;
    bool newline = false;  // first on its line
    std::string text;      // Word, Punct, and Str without ${...}
    std::int64_t number = 0;
    std::vector<Piece> pieces;  // Str with ${...}
};

constexpr std::array<std::string_view, 15> kKeywords{"let", "fn",       "if",  "else", "for", "in",   "while", "return",
                                                     "break", "continue", "and", "or",   "not", "true", "false"};
bool isKeyword(std::string_view s) { return s == "null" || std::ranges::find(kKeywords, s) != kKeywords.end(); }

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isWordStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

[[noreturn]] void syntaxError(const std::string& display, Pos p, std::string message, std::string help = {}) {
    diag::Error e = diag::makeError("E0901", std::move(message));
    e.loc = diag::SourceLoc{display, p.line, p.col, p.len};
    if (!help.empty()) e.help.push_back(std::move(help));
    throw ScriptError{std::move(e)};
}

class Lexer {
public:
    Lexer(std::string_view s, std::uint32_t file, const std::string& display) : s_(s), file_(file), display_(display) {
        if (s_.starts_with("\xEF\xBB\xBF")) i_ = lineStart_ = 3;
    }

    // Until the end of the text, or (inString) the '}' that closes a ${...}.
    std::vector<Token> run(bool inString, int depth) {
        std::vector<Token> out;
        int braces = 0;
        for (;;) {
            const bool newline = skipSpace(inString);
            Token t;
            t.pos = here();
            t.newline = newline || out.empty();
            if (i_ == s_.size()) {
                if (inString) fail(t.pos, "a ${...} in a string is not closed");
                out.push_back(std::move(t));
                return out;
            }
            const char c = s_[i_];
            if (inString && c == '}' && braces == 0) {
                ++i_;
                out.push_back(std::move(t));
                return out;
            }
            const std::size_t start = i_;
            if (isDigit(c)) {
                t.kind = Tok::Int;
                while (i_ < s_.size() && (isDigit(s_[i_]) || isWordStart(s_[i_]))) ++i_;
                const auto digits = s_.substr(start, i_ - start);
                const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), t.number);
                t.pos.len = static_cast<std::uint32_t>(digits.size());
                if (ec != std::errc() || end != digits.data() + digits.size())
                    fail(t.pos, std::format("'{}' is not a whole number", digits));
                if (i_ + 1 < s_.size() && s_[i_] == '.' && isDigit(s_[i_ + 1]))
                    fail(t.pos, "numbers with a fraction are not supported", "write a version as a string: \"1.2\"");
            } else if (isWordStart(c)) {
                t.kind = Tok::Word;
                while (i_ < s_.size() && (isDigit(s_[i_]) || isWordStart(s_[i_]))) ++i_;
                t.text = s_.substr(start, i_ - start);
            } else if (c == '"' || c == '\'') {
                string(t, depth);
            } else {
                punct(t);
                if (t.text == "{") ++braces;
                if (t.text == "}") --braces;
            }
            t.pos.len = static_cast<std::uint32_t>(i_ - start);
            out.push_back(std::move(t));
        }
    }

private:
    [[noreturn]] void fail(Pos p, std::string message, std::string help = {}) const {
        syntaxError(display_, p, std::move(message), std::move(help));
    }
    Pos here() const { return {file_, line_, static_cast<std::uint32_t>(i_ - lineStart_ + 1), 1}; }

    // Returns whether a line ended.
    bool skipSpace(bool inString) {
        bool newline = false;
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == '\n') {
                if (inString) fail(here(), "a ${...} in a string is not closed on its line");
                newline = true;
                lineStart_ = ++i_;
                ++line_;
            } else if (c == ' ' || c == '\t' || c == '\r') {
                ++i_;
            } else if (c == '#' && !inString) {
                while (i_ < s_.size() && s_[i_] != '\n') ++i_;
            } else {
                break;
            }
        }
        return newline;
    }

    void punct(Token& t) {
        t.kind = Tok::Punct;
        const std::string_view two = s_.substr(i_, 2);
        for (std::string_view p : {"==", "!=", "<=", ">=", "+=", "-="})
            if (two == p) {
                t.text = p;
                i_ += 2;
                return;
            }
        for (const auto& [wrong, right] : {std::pair<std::string_view, std::string_view>{"&&", "and"}, {"||", "or"}})
            if (two == wrong) fail({t.pos.file, t.pos.line, t.pos.col, 2}, std::format("unexpected '{}'", wrong), std::format("write '{}'", right));
        const char c = s_[i_];
        if (std::string_view("()[]{},.=<>+-*/%?:;").find(c) == std::string_view::npos) {
            if (c == '!') fail(t.pos, "unexpected '!'", "write 'not'");
            if (c == '$') fail(t.pos, "unexpected '$'", "a variable is written without '$'; ${name} works inside \"...\"");
            fail(t.pos, c > ' ' && c < 127 ? std::format("unexpected '{}'", c) : "unexpected character");
        }
        t.text = c;
        ++i_;
    }

    void string(Token& t, int depth) {
        t.kind = Tok::Str;
        const char quote = s_[i_++];
        const Pos open = t.pos;
        std::string text;
        for (;;) {
            if (i_ == s_.size() || s_[i_] == '\n') fail(open, "a string is not closed on its line");
            const Pos at = here();
            const char c = s_[i_++];
            if (c == quote) break;
            if (quote == '\'') {
                text += c;  // '...' is literal, as in TOML
            } else if (c == '\\') {
                if (i_ == s_.size()) continue;  // reported above
                const char e = s_[i_++];
                switch (e) {
                    case 'n': text += '\n'; break;
                    case 't': text += '\t'; break;
                    case 'r': text += '\r'; break;
                    case '\\': case '"': case '$': text += e; break;
                    default:
                        fail({at.file, at.line, at.col, 2}, "unknown escape in a string",
                             "use \\n, \\t, \\r, \\\\, \\\" or \\$, or a '...' string, which has no escapes");
                }
            } else if (c == '$' && i_ < s_.size() && s_[i_] == '{') {
                ++i_;
                const std::string_view rest = s_.substr(i_);
                if (rest.starts_with("in:") || rest.starts_with("out:"))
                    fail(at, "\"...\" fills in ${...} from the script",
                         "write a placeholder of a generate step in a '...' string, or as \\${in:...}");
                if (depth >= 8) fail(at, "strings are nested too deeply");
                if (!text.empty()) t.pieces.push_back({std::move(text), {}});
                text.clear();
                t.pieces.push_back({{}, run(true, depth + 1)});
            } else {
                text += c;
            }
        }
        if (t.pieces.empty()) t.text = std::move(text);
        else if (!text.empty()) t.pieces.push_back({std::move(text), {}});
    }

    std::string_view s_;
    std::uint32_t file_;
    const std::string& display_;
    std::size_t i_ = 0, lineStart_ = 0;
    std::uint32_t line_ = 1;
};

class Parser {
public:
    Parser(std::span<const Token> tokens, const std::string& display, int nesting = 0)
        : t_(tokens), display_(display), nesting_(nesting) {}

    NodePtr script() {
        auto body = make(NodeKind::Body, peek().pos);
        while (peek().kind != Tok::End) statementInto(*body);
        return body;
    }

    NodePtr onlyExpression() {
        ++brackets_;
        auto e = expression();
        if (peek().kind != Tok::End) unexpected("'}'");
        return e;
    }

private:
    struct Nest {
        explicit Nest(Parser& p) : p_(p) {
            if (++p_.nesting_ > kMaxNesting) p_.fail(p_.peek().pos, "the script is nested too deeply");
        }
        ~Nest() { --p_.nesting_; }
        Nest(const Nest&) = delete;
        Nest& operator=(const Nest&) = delete;
        Parser& p_;
    };

    [[noreturn]] void fail(Pos p, std::string message, std::string help = {}) const {
        syntaxError(display_, p, std::move(message), std::move(help));
    }
    [[noreturn]] void unexpected(std::string_view wanted, std::string help = {}) const {
        const Token& t = peek();
        const std::string found = t.kind == Tok::End ? "the end of the file"
                                  : t.kind == Tok::Str ? "a string"
                                  : t.kind == Tok::Int ? "a number"
                                                       : std::format("'{}'", t.text);
        fail(t.pos, std::format("expected {}, found {}", wanted, found), std::move(help));
    }

    const Token& peek(std::size_t n = 0) const { return t_[std::min(i_ + n, t_.size() - 1)]; }
    const Token& next() {
        const Token& t = peek();
        if (i_ + 1 < t_.size()) ++i_;
        return t;
    }
    // Whether the next token goes on with the current expression: outside of
    // brackets a new line starts a new statement.
    bool continues() const { return brackets_ > 0 || !peek().newline; }
    bool is(std::string_view text, std::size_t n = 0) const {
        const Token& t = peek(n);
        return (t.kind == Tok::Punct || t.kind == Tok::Word) && t.text == text;
    }
    bool accept(std::string_view text) { return is(text) && (next(), true); }
    void expect(std::string_view text, std::string help = {}) {
        if (!accept(text)) unexpected(std::format("'{}'", text), std::move(help));
    }

    static NodePtr make(NodeKind k, Pos p) {
        auto n = std::make_unique<Node>();
        n->kind = k;
        n->pos = p;
        return n;
    }
    template <class... Kids>
    static NodePtr make(NodeKind k, Pos p, NodePtr first, Kids... rest) {
        auto n = make(k, p);
        n->kids.push_back(std::move(first));
        (n->kids.push_back(std::move(rest)), ...);
        return n;
    }

    void name(Node& n, std::string_view what) {
        if (peek().kind != Tok::Word) unexpected(what);
        if (isKeyword(peek().text)) fail(peek().pos, std::format("'{}' is a word of the language and cannot be a name", peek().text));
        n.namePos.push_back(peek().pos);
        n.names.push_back(next().text);
    }

    // ---- statements

    void statementInto(Node& body) {
        if (accept(";")) return;
        body.kids.push_back(statement());
        const Token& t = peek();
        if (t.kind != Tok::End && !t.newline && !is(";") && !is("}"))
            unexpected("the end of the line", is("=") ? "" : "put each statement on its own line, or separate them with ';'");
    }

    NodePtr block() {
        const Nest nest(*this);
        auto body = make(NodeKind::Body, peek().pos);
        const Pos open = peek().pos;
        expect("{");
        const int brackets = std::exchange(brackets_, 0);
        const bool noBlock = std::exchange(noBlock_, false);
        while (!is("}")) {
            if (peek().kind == Tok::End) fail(open, "this '{' is not closed");
            statementInto(*body);
        }
        next();
        brackets_ = brackets;
        noBlock_ = noBlock;
        return body;
    }

    // The expression in front of a statement's own block: `if f(x) {` does
    // not configure the result of f.
    NodePtr header() {
        const bool noBlock = std::exchange(noBlock_, true);
        auto e = expression();
        noBlock_ = noBlock;
        return e;
    }

    NodePtr statement() {
        const Token& t = peek();
        if (t.kind == Tok::Word) {
            if (t.text == "let") return let();
            if (t.text == "fn") return function();
            if (t.text == "if") return ifStatement();
            if (t.text == "for") {
                auto n = make(NodeKind::For, next().pos);
                loopVariables(*n);
                n->kids.push_back(header());
                n->kids.push_back(block());
                return n;
            }
            if (t.text == "while") {
                auto n = make(NodeKind::While, next().pos);
                n->kids.push_back(header());
                n->kids.push_back(block());
                return n;
            }
            if (t.text == "return") {
                auto n = make(NodeKind::Return, next().pos);
                if (peek().kind != Tok::End && !peek().newline && !is("}") && !is(";")) n->kids.push_back(expression());
                return n;
            }
            if (t.text == "break") return make(NodeKind::Break, next().pos);
            if (t.text == "continue") return make(NodeKind::Continue, next().pos);
            if (t.text == "else") fail(t.pos, "'else' without an 'if' before it");
        }
        NodePtr e;
        if (t.kind == Tok::Str && t.pieces.empty() && (is("=", 1) || is("+=", 1) || is("-=", 1) || is("{", 1))) {
            // "a-b" = 1 sets a key that is not a plain word, as in TOML.
            e = make(NodeKind::Member, t.pos, make(NodeKind::Name, t.pos));
            e->kids[0]->text = "this";
            e->text = next().text;
        } else {
            e = expression();
        }
        const bool place = e->kind == NodeKind::Name || e->kind == NodeKind::Member || e->kind == NodeKind::Index;
        for (const auto& [text, op] : {std::pair<std::string_view, Op>{"=", Op::None}, {"+=", Op::Add}, {"-=", Op::Sub}}) {
            if (!is(text) || peek().newline) continue;
            if (!place) fail(e->pos, std::format("cannot assign to this with '{}'", text));
            const Pos p = next().pos;
            auto value = expression();
            auto n = make(NodeKind::Assign, p, std::move(e), std::move(value));
            n->op = op;
            return n;
        }
        if (place && is("{") && !peek().newline) {
            const Pos p = e->pos;
            auto body = block();
            return make(NodeKind::Configure, p, std::move(e), std::move(body));
        }
        if (e->kind != NodeKind::Call && e->kind != NodeKind::CallBlock) {
            if (e->kind == NodeKind::Name && peek().kind == Tok::Word && !peek().newline)
                fail(e->pos, std::format("unexpected '{}'", e->text), std::format("to create a variable, write: let {} = ...", peek().text));
            fail(e->pos, "this value is not used", "assign it with '=', or call a function");
        }
        return e;
    }

    NodePtr let() {
        auto n = make(NodeKind::Let, next().pos);
        name(*n, "a variable name");
        n->text = n->names.front();
        n->pos = n->namePos.front();
        expect("=", std::format("let {} = ...", n->text));
        n->kids.push_back(expression());
        return n;
    }

    NodePtr function() {
        next();
        auto n = make(NodeKind::Fn, peek().pos);
        name(*n, "a function name");
        n->text = n->names.front();
        n->names.clear();
        n->namePos.clear();
        expect("(");
        ++brackets_;
        while (!is(")")) {
            name(*n, "a parameter name");
            if (std::ranges::count(n->names, n->names.back()) > 1)
                fail(n->namePos.back(), std::format("parameter '{}' appears twice", n->names.back()));
            n->kids.push_back(accept("=") ? expression() : nullptr);
            if (!accept(",") && !is(")")) unexpected("',' or ')'");
        }
        --brackets_;
        next();
        n->kids.push_back(block());
        return n;
    }

    NodePtr ifStatement() {
        auto n = make(NodeKind::If, next().pos);
        n->kids.push_back(header());
        n->kids.push_back(block());
        while (accept("else")) {
            if (accept("if")) {
                n->kids.push_back(header());
                n->kids.push_back(block());
                continue;
            }
            n->kids.push_back(block());
            break;
        }
        return n;
    }

    void loopVariables(Node& n) {
        name(n, "a variable name");
        if (accept(",")) name(n, "a second variable name");
        expect("in");
    }

    // ---- expressions

    NodePtr expression() {
        const Nest nest(*this);
        auto c = binary(0);
        if (!is("?") || !continues()) return c;
        const Pos p = next().pos;
        auto a = expression();
        expect(":");
        auto b = expression();
        return make(NodeKind::Ternary, p, std::move(c), std::move(a), std::move(b));
    }

    // The operator at the next token on this precedence level, or None; `words` is its token count.
    Op operatorAt(int level, std::size_t& words) const {
        words = 1;
        if (!continues()) return Op::None;
        switch (level) {
            case 0: return is("or") ? Op::Or : Op::None;
            case 1: return is("and") ? Op::And : Op::None;
            case 2:
                if (is("not") && is("in", 1)) return words = 2, Op::NotIn;
                for (const auto& [text, op] : {std::pair<std::string_view, Op>{"==", Op::Eq}, {"!=", Op::Ne}, {"<", Op::Lt},
                                               {"<=", Op::Le}, {">", Op::Gt}, {">=", Op::Ge}, {"in", Op::In}})
                    if (is(text)) return op;
                return Op::None;
            case 3: return is("+") ? Op::Add : is("-") ? Op::Sub : Op::None;
            default: return is("*") ? Op::Mul : is("/") ? Op::Div : is("%") ? Op::Mod : Op::None;
        }
    }

    NodePtr binary(int level) {
        if (level == 5) return unary();
        if (level == 2 && is("not")) {
            const Nest nest(*this);
            auto n = make(NodeKind::Unary, next().pos);
            n->op = Op::Not;
            n->kids.push_back(binary(2));
            return n;
        }
        auto left = binary(level + 1);
        std::size_t words = 1;
        for (std::size_t chain = 0;; ++chain) {
            const Op op = operatorAt(level, words);
            if (op == Op::None) return left;
            const Pos p = peek().pos;
            if (chain == kMaxChain) fail(p, "the expression is too long", "split it with variables, or use a list and join()");
            if (level == 2 && chain == 1) fail(p, "comparisons cannot be chained", "combine them with 'and'");
            i_ += words;
            auto right = binary(level + 1);
            left = make(NodeKind::Binary, p, std::move(left), std::move(right));
            left->op = op;
        }
    }

    NodePtr unary() {
        if (!is("-")) return postfix();
        const Nest nest(*this);
        auto n = make(NodeKind::Unary, next().pos);
        n->op = Op::Neg;
        n->kids.push_back(unary());
        return n;
    }

    NodePtr postfix() {
        auto e = primary();
        for (std::size_t chain = 0; continues(); ++chain) {
            if (chain == kMaxChain) fail(peek().pos, "the expression is too long");
            if (is("(")) {
                if (e->kind != NodeKind::Name) fail(peek().pos, "only a function can be called");
                arguments(*e);
            } else if (is(".")) {
                next();
                const Token& k = peek();
                if (k.kind != Tok::Word && !(k.kind == Tok::Str && k.pieces.empty())) unexpected("a key after '.'");
                e = make(NodeKind::Member, k.pos, std::move(e));
                e->text = next().text;
            } else if (is("[")) {
                const Pos p = next().pos;
                ++brackets_;
                auto key = expression();
                --brackets_;
                expect("]");
                e = make(NodeKind::Index, p, std::move(e), std::move(key));
            } else if (is("{") && e->kind == NodeKind::Call && !noBlock_) {
                const Pos p = e->pos;
                auto body = block();
                e = make(NodeKind::CallBlock, p, std::move(e), std::move(body));
            } else {
                break;
            }
        }
        return e;
    }

    void arguments(Node& call) {
        next();
        call.kind = NodeKind::Call;
        ++brackets_;
        const bool noBlock = std::exchange(noBlock_, false);
        while (!is(")")) {
            if (peek().kind == Tok::Word && is("=", 1)) {
                name(call, "an argument name");
                if (std::ranges::count(call.names, call.names.back()) > 1)
                    fail(call.namePos.back(), std::format("argument '{}' is given twice", call.names.back()));
                next();
            } else {
                if (!call.names.empty() && !call.names.back().empty())
                    fail(peek().pos, "an argument by position cannot follow one by name");
                call.names.emplace_back();
                call.namePos.push_back(peek().pos);
            }
            call.kids.push_back(expression());
            if (!accept(",") && !is(")")) unexpected("',' or ')'");
        }
        --brackets_;
        noBlock_ = noBlock;
        next();
    }

    NodePtr primary() {
        const Token& t = peek();
        if (t.kind == Tok::Int) {
            auto n = make(NodeKind::Int, next().pos);
            n->number = t.number;
            return n;
        }
        if (t.kind == Tok::Str) return stringLiteral(next());
        if (is("(")) {
            next();
            ++brackets_;
            const bool noBlock = std::exchange(noBlock_, false);
            auto e = expression();
            --brackets_;
            noBlock_ = noBlock;
            expect(")");
            return e;
        }
        if (is("[")) return list();
        if (is("{")) return dict();
        if (t.kind == Tok::Word) {
            if (t.text == "true" || t.text == "false") {
                auto n = make(NodeKind::Bool, next().pos);
                n->number = t.text == "true";
                return n;
            }
            if (t.text == "null") return make(NodeKind::Null, next().pos);
            if (!isKeyword(t.text)) {
                auto n = make(NodeKind::Name, next().pos);
                n->text = t.text;
                return n;
            }
        }
        unexpected("a value");
    }

    NodePtr stringLiteral(const Token& t) {
        if (t.pieces.empty()) {
            auto n = make(NodeKind::Str, t.pos);
            n->text = t.text;
            return n;
        }
        auto n = make(NodeKind::Interpolate, t.pos);
        for (const auto& p : t.pieces) {
            if (p.tokens.empty()) {
                n->kids.push_back(make(NodeKind::Str, t.pos));
                n->kids.back()->text = p.text;
            } else {
                n->kids.push_back(Parser(p.tokens, display_, nesting_).onlyExpression());
            }
        }
        return n;
    }

    NodePtr list() {
        auto n = make(NodeKind::List, next().pos);
        ++brackets_;
        const bool noBlock = std::exchange(noBlock_, false);
        while (!is("]")) {
            n->kids.push_back(expression());
            if (n->kids.size() == 1 && accept("for")) {
                n->kind = NodeKind::Comprehension;
                loopVariables(*n);
                n->kids.push_back(expression());
                if (accept("if")) n->kids.push_back(expression());
                if (!is("]")) unexpected("']'");
                break;
            }
            if (!accept(",") && !is("]")) unexpected("',' or ']'");
        }
        --brackets_;
        noBlock_ = noBlock;
        next();
        return n;
    }

    NodePtr dict() {
        const Nest nest(*this);
        auto n = make(NodeKind::Dict, next().pos);
        ++brackets_;
        const bool noBlock = std::exchange(noBlock_, false);
        while (!is("}")) {
            const Token& k = peek();
            if (k.kind != Tok::Word && !(k.kind == Tok::Str && k.pieces.empty())) unexpected("a key", "a dict is written { key = value, ... }");
            if (std::ranges::find(n->names, k.text) != n->names.end()) fail(k.pos, std::format("key '{}' appears twice", k.text));
            n->names.push_back(k.text);
            n->namePos.push_back(k.pos);
            next();
            expect("=", "a dict is written { key = value, ... }");
            n->kids.push_back(expression());
            if (!accept(",") && !is("}")) unexpected("',' or '}'");
        }
        --brackets_;
        noBlock_ = noBlock;
        next();
        return n;
    }

    std::span<const Token> t_;
    const std::string& display_;
    std::size_t i_ = 0;
    int nesting_ = 0;
    int brackets_ = 0;      // inside ( [ or a dict: lines do not end statements
    bool noBlock_ = false;  // in an if/for/while header: '{' starts its block
};

}  // namespace

NodePtr parseScript(std::string_view text, std::uint32_t file, const std::string& display) {
    const auto tokens = Lexer(text, file, display).run(false, 0);
    return Parser(tokens, display).script();
}

}  // namespace windhover::manifest::script
