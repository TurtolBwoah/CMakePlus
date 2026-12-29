#include <windhover/fp/tokens.hpp>

#include <cstdint>
#include <vector>

namespace windhover::fp {

namespace {

// One character of the logical source (line splices removed), with the
// physical position of the byte it came from.
struct Ch {
    char c;
    std::uint32_t line, col, at;
};

bool isIdentStart(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80;
}
bool isIdentChar(unsigned char c) { return isIdentStart(c) || (c >= '0' && c <= '9'); }
bool isDigit(unsigned char c) { return c >= '0' && c <= '9'; }
bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\f' || c == '\v' || c == '\r'; }

// Calls `onToken(from, to, s)` with the characters of every token and
// `onNewline(line)` for every newline that is not part of one; false when the
// text cannot be lexed with certainty.
template <class OnToken, class OnNewline>
bool lex(std::string_view text, OnToken&& onToken, OnNewline&& onNewline) {
    // Trigraphs (C, or -trigraphs) can form splices and comment markers; give up.
    for (std::size_t i = 0; i + 2 < text.size(); ++i)
        if (text[i] == '?' && text[i + 1] == '?' && std::string_view("=/'()!<>-").find(text[i + 2]) != std::string_view::npos)
            return false;

    // Translation phase 2: a backslash, optional horizontal space (GCC and
    // Clang accept it with a warning) and a newline join two lines.
    std::vector<Ch> s;
    s.reserve(text.size());
    std::uint32_t line = 1, col = 1;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '\\') {
            std::size_t j = i + 1;
            while (j < text.size() && isSpace(text[j])) ++j;
            if (j < text.size() && text[j] == '\n') {
                i = j + 1;
                ++line;
                col = 1;
                continue;
            }
        }
        s.push_back(Ch{text[i], line, col, static_cast<std::uint32_t>(i)});
        if (text[i] == '\n') {
            ++line;
            col = 1;
        } else {
            ++col;
        }
        ++i;
    }

    auto at = [&](std::size_t k) -> char { return k < s.size() ? s[k].c : '\0'; };

    bool headerArmed = false;  // a '<' now starts a header name
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i].c;
        if (c == '\n') {
            // Real newlines end directives; one inside a comment does not.
            onNewline(s[i].line);
            headerArmed = false;
            ++i;
            continue;
        }
        if (isSpace(c)) {
            ++i;
            continue;
        }
        if (c == '/' && at(i + 1) == '/') {
            while (i < s.size() && s[i].c != '\n') ++i;
            continue;
        }
        if (c == '/' && at(i + 1) == '*') {
            std::size_t k = i + 2;
            while (k + 1 < s.size() && !(s[k].c == '*' && s[k + 1].c == '/')) ++k;
            if (k + 1 >= s.size()) return false;  // unterminated
            i = k + 2;
            continue;
        }
        const std::size_t start = i;
        auto quoted = [&](char q) {
            // From the opening quote at i to the closing one, or to the end of
            // the line (an unterminated literal: hash the rest of the line).
            ++i;
            while (i < s.size() && s[i].c != '\n') {
                if (s[i].c == '\\' && i + 1 < s.size() && s[i + 1].c != '\n') {
                    i += 2;
                    continue;
                }
                if (s[i++].c == q) return;
            }
        };
        bool armNext = false;
        if (headerArmed && c == '<') {
            while (i < s.size() && s[i].c != '\n' && s[i].c != '>') ++i;
            if (at(i) == '>') ++i;
        } else if (isIdentStart(static_cast<unsigned char>(c))) {
            while (i < s.size() && isIdentChar(static_cast<unsigned char>(s[i].c))) ++i;
            std::string word;
            for (std::size_t k = start; k < i; ++k) word += s[k].c;
            armNext = word == "include" || word == "include_next" || word == "import" || word == "embed" ||
                      word == "__has_include" || word == "__has_include_next" || word == "__has_embed";
            const bool raw = word == "R" || word == "u8R" || word == "uR" || word == "UR" || word == "LR";
            const bool prefix = word == "L" || word == "u" || word == "U" || word == "u8";
            if (raw && at(i) == '"') {
                // R"delim( ... )delim"
                std::size_t k = i + 1;
                std::string delim;
                while (k < s.size() && delim.size() <= 16 && s[k].c != '(' &&
                       std::string_view(" ()\\\t\v\f\r\n\"").find(s[k].c) == std::string_view::npos)
                    delim += s[k++].c;
                if (at(k) == '(' && delim.size() <= 16) {
                    const std::string close = ")" + delim + "\"";
                    std::size_t m = k + 1;
                    bool found = false;
                    for (; m + close.size() <= s.size(); ++m) {
                        std::size_t n = 0;
                        while (n < close.size() && s[m + n].c == close[n]) ++n;
                        if (n == close.size()) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) return false;
                    i = m + close.size();
                } else {
                    quoted('"');
                }
            } else if ((prefix || raw) && (at(i) == '"' || at(i) == '\'')) {
                quoted(at(i));
            }
        } else if (isDigit(static_cast<unsigned char>(c)) || (c == '.' && isDigit(static_cast<unsigned char>(at(i + 1))))) {
            ++i;
            while (i < s.size()) {
                const char d = s[i].c;
                if ((d == 'e' || d == 'E' || d == 'p' || d == 'P') && (at(i + 1) == '+' || at(i + 1) == '-')) {
                    i += 2;
                } else if (d == '\'' && isIdentChar(static_cast<unsigned char>(at(i + 1)))) {
                    i += 2;  // digit separator
                } else if (isIdentChar(static_cast<unsigned char>(d)) || d == '.') {
                    ++i;
                } else {
                    break;
                }
            }
        } else if (c == '"' || c == '\'') {
            quoted(c);
        } else {
            ++i;  // one punctuator character; every one is hashed with its position
            armNext = headerArmed && c == '(';
        }
        onToken(start, i, s);
        headerArmed = armNext;
    }
    return true;
}

// The bytes of a token as they are in the file, line splices included.
std::string_view physical(std::string_view text, const std::vector<Ch>& s, std::size_t from, std::size_t to) {
    return text.substr(s[from].at, s[to - 1].at + 1 - s[from].at);
}

}  // namespace

std::optional<TokenHash> tokenPositionHash(std::string_view text) {
    TokenHash result;
    Hasher h;
    h.field("kind", "token-positions-v1");
    // Newlines are hashed when a token follows (those after the last one change nothing).
    std::vector<std::uint32_t> pendingNewlines;
    const bool ok = lex(
        text,
        [&](std::size_t from, std::size_t to, const std::vector<Ch>& s) {
            for (auto l : pendingNewlines) h.field("n", l);
            pendingNewlines.clear();
            const std::string_view token = physical(text, s, from, to);
            if (token.contains("__TIMESTAMP__") || token.contains('\\')) {
                std::string word;
                for (std::size_t k = from; k < to; ++k) word += s[k].c;
                if (word == "__TIMESTAMP__") result.usesTimestamp = true;
            }
            h.field("t", (std::uint64_t{s[from].line} << 32) | s[from].col);
            h.field("b", token);
        },
        [&](std::uint32_t line) { pendingNewlines.push_back(line); });
    if (!ok) return std::nullopt;
    result.hash = h.finish();
    return result;
}

std::optional<std::vector<Token>> tokenize(std::string_view text) {
    std::vector<Token> tokens;
    bool first = true, spliced = false;
    const bool ok = lex(
        text,
        [&](std::size_t from, std::size_t to, const std::vector<Ch>& s) {
            const auto token = physical(text, s, from, to);
            spliced |= token.size() != to - from && isIdentStart(static_cast<unsigned char>(token[0]));
            tokens.push_back({token, s[from].line, s[from].col, first, isIdentStart(static_cast<unsigned char>(token[0])) && !token.ends_with('"') && !token.ends_with('\'')});
            first = false;
        },
        [&](std::uint32_t) { first = true; });
    if (!ok || spliced) return std::nullopt;
    return tokens;
}

}  // namespace windhover::fp
