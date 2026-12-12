#include <cmakeplus/pkg/json.hpp>

#include <cstdlib>
#include <format>

namespace cmakeplus::pkg::json {

namespace {

const std::vector<Value> kNoItems;

class Reader {
public:
    explicit Reader(std::string_view t) : t_(t) {}

    diag::Result<Value> document() {
        Value v;
        if (!value(v, 0)) return fail();
        ws();
        if (p_ != t_.size()) {
            err_ = "unexpected text after the document";
            return fail();
        }
        return v;
    }

private:
    std::string_view t_;
    std::size_t p_ = 0;
    std::string err_;

    diag::Result<Value> fail() const {
        return diag::fail("E3190", std::format("invalid JSON at offset {}: {}", p_, err_));
    }
    void ws() {
        while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\t' || t_[p_] == '\n' || t_[p_] == '\r')) ++p_;
    }
    bool expect(std::string_view lit) {
        if (t_.substr(p_, lit.size()) != lit) {
            err_ = std::format("expected '{}'", lit);
            return false;
        }
        p_ += lit.size();
        return true;
    }

    bool value(Value& v, int depth) {
        if (depth > 256) {
            err_ = "nesting too deep";
            return false;
        }
        ws();
        if (p_ >= t_.size()) {
            err_ = "unexpected end of input";
            return false;
        }
        const char c = t_[p_];
        switch (c) {
            case 'n': v.kind = Value::Kind::Null; return expect("null");
            case 't': v.kind = Value::Kind::Bool; v.boolean = true; return expect("true");
            case 'f': v.kind = Value::Kind::Bool; v.boolean = false; return expect("false");
            case '"': v.kind = Value::Kind::String; return string(v.string);
            case '[': {
                v.kind = Value::Kind::Array;
                ++p_;
                ws();
                if (p_ < t_.size() && t_[p_] == ']') {
                    ++p_;
                    return true;
                }
                for (;;) {
                    Value item;
                    if (!value(item, depth + 1)) return false;
                    v.array.push_back(std::move(item));
                    ws();
                    if (p_ < t_.size() && t_[p_] == ',') {
                        ++p_;
                        continue;
                    }
                    return expect("]");
                }
            }
            case '{': {
                v.kind = Value::Kind::Object;
                ++p_;
                ws();
                if (p_ < t_.size() && t_[p_] == '}') {
                    ++p_;
                    return true;
                }
                for (;;) {
                    ws();
                    std::string key;
                    if (p_ >= t_.size() || t_[p_] != '"') {
                        err_ = "expected a string key";
                        return false;
                    }
                    if (!string(key)) return false;
                    ws();
                    if (!expect(":")) return false;
                    Value item;
                    if (!value(item, depth + 1)) return false;
                    v.object.emplace_back(std::move(key), std::move(item));
                    ws();
                    if (p_ < t_.size() && t_[p_] == ',') {
                        ++p_;
                        continue;
                    }
                    return expect("}");
                }
            }
            default:
                if (c == '-' || (c >= '0' && c <= '9')) return number(v);
                err_ = std::format("unexpected character '{}'", c);
                return false;
        }
    }

    bool number(Value& v) {
        const std::size_t start = p_;
        if (t_[p_] == '-') ++p_;
        auto digits = [&] {
            const std::size_t s = p_;
            while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
            return p_ > s;
        };
        if (!digits()) {
            err_ = "invalid number";
            return false;
        }
        if (p_ < t_.size() && t_[p_] == '.') {
            ++p_;
            if (!digits()) {
                err_ = "invalid number";
                return false;
            }
        }
        if (p_ < t_.size() && (t_[p_] == 'e' || t_[p_] == 'E')) {
            ++p_;
            if (p_ < t_.size() && (t_[p_] == '+' || t_[p_] == '-')) ++p_;
            if (!digits()) {
                err_ = "invalid number";
                return false;
            }
        }
        v.kind = Value::Kind::Number;
        // strtod: libc++ 18 has no floating-point from_chars. cmakeplus
        // never calls setlocale, so the decimal point is '.'.
        const std::string text(t_.substr(start, p_ - start));
        v.number = std::strtod(text.c_str(), nullptr);
        return true;
    }

    static void utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(std::uint32_t& cp) {
        if (p_ + 4 > t_.size()) {
            err_ = "truncated \\u escape";
            return false;
        }
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = t_[p_++];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= static_cast<std::uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= static_cast<std::uint32_t>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= static_cast<std::uint32_t>(h - 'A' + 10);
            else {
                err_ = "invalid \\u escape";
                return false;
            }
        }
        return true;
    }

    bool string(std::string& out) {
        ++p_;  // opening quote
        for (;;) {
            if (p_ >= t_.size()) {
                err_ = "unterminated string";
                return false;
            }
            const char c = t_[p_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) {
                err_ = "control character in string";
                return false;
            }
            if (c != '\\') {
                out += c;
                continue;
            }
            if (p_ >= t_.size()) {
                err_ = "unterminated string";
                return false;
            }
            const char e = t_[p_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && t_.substr(p_, 2) == "\\u") {
                        p_ += 2;
                        std::uint32_t lo = 0;
                        if (!hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else {
                            utf8(out, 0xFFFD);
                            cp = lo;
                        }
                    }
                    if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;
                    utf8(out, cp);
                    break;
                }
                default: err_ = "invalid escape"; return false;
            }
        }
    }
};

}  // namespace

const Value* Value::get(std::string_view key) const noexcept {
    if (kind != Kind::Object) return nullptr;
    for (const auto& [k, v] : object)
        if (k == key) return &v;
    return nullptr;
}

std::string_view Value::str(std::string_view key) const noexcept {
    const Value* v = get(key);
    return v && v->kind == Kind::String ? std::string_view(v->string) : std::string_view();
}

const std::vector<Value>& Value::items() const noexcept { return kind == Kind::Array ? array : kNoItems; }

diag::Result<Value> parse(std::string_view text) { return Reader(text).document(); }

std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                else out += c;
        }
    }
    return out;
}

}  // namespace cmakeplus::pkg::json
