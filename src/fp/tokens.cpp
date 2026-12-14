#include <cmakeplus/fp/tokens.hpp>

#include <cstdint>
#include <vector>

namespace cmakeplus::fp {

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

}  // namespace

std::optional<TokenHash> tokenPositionHash(std::string_view text) {
    // Trigraphs (C, or -trigraphs) can form splices and comment markers; give up.
    for (std::size_t i = 0; i + 2 < text.size(); ++i)
        if (text[i] == '?' && text[i + 1] == '?' && std::string_view("=/'()!<>-").find(text[i + 2]) != std::string_view::npos)
            return std::nullopt;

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

    TokenHash result;
    Hasher h;
    h.field("kind", "token-positions-v1");
    // A token: its position and its physical bytes (splices included).
    std::vector<std::uint32_t> pendingNewlines;
    auto emit = [&](std::size_t from, std::size_t to) {
        for (auto l : pendingNewlines) h.field("n", l);
        pendingNewlines.clear();
        const std::uint64_t pos = (std::uint64_t{s[from].line} << 32) | s[from].col;
        const std::size_t end = s[to - 1].at + 1;
        h.field("t", pos);
        h.field("b", text.substr(s[from].at, end - s[from].at));
    };
    auto at = [&](std::size_t k) -> char { return k < s.size() ? s[k].c : '\0'; };

    bool headerArmed = false;  // a '<' now starts a header name
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i].c;
        if (c == '\n') {
            // Real newlines end directives; one inside a comment does not.
            // Hashed when a token follows (newlines after the last one change nothing).
            pendingNewlines.push_back(s[i].line);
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
            if (k + 1 >= s.size()) return std::nullopt;  // unterminated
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
            if (word == "__TIMESTAMP__") result.usesTimestamp = true;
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
                    if (!found) return std::nullopt;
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
        emit(start, i);
        headerArmed = armNext;
    }
    result.hash = h.finish();
    return result;
}

}  // namespace cmakeplus::fp
