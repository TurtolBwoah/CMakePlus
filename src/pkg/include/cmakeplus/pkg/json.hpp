// A small JSON reader and writer helpers, for vcpkg manifests, the CMake File
// API and CPS files (Doc 9). Not a general-purpose library: numbers are
// doubles, objects keep their key order, and nesting is limited to 256 levels.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cmakeplus::pkg::json {

// An object member. Not std::pair: pair<string, Value> inside Value needs a
// complete Value, which Clang with libstdc++ enforces (vector allows incomplete).
struct Member;

struct Value {
    enum class Kind : std::uint8_t { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Value> array;
    std::vector<Member> object;  // in document order

    [[nodiscard]] bool isNull() const noexcept { return kind == Kind::Null; }
    [[nodiscard]] bool isString() const noexcept { return kind == Kind::String; }
    [[nodiscard]] bool isArray() const noexcept { return kind == Kind::Array; }
    [[nodiscard]] bool isObject() const noexcept { return kind == Kind::Object; }
    // Member lookup (first match); nullptr if absent or not an object.
    [[nodiscard]] const Value* get(std::string_view key) const noexcept;
    // The string value of a member, or "" if absent or not a string.
    [[nodiscard]] std::string_view str(std::string_view key) const noexcept;
    // Array elements, or an empty range if not an array.
    [[nodiscard]] const std::vector<Value>& items() const noexcept;
};

struct Member {
    std::string first;  // key
    Value second;
};

// Parses a complete JSON document. Errors carry code E3190 and the byte
// offset in the message.
[[nodiscard]] diag::Result<Value> parse(std::string_view text);

// The text between the quotes of a JSON string literal for `s`.
[[nodiscard]] std::string escape(std::string_view s);

}  // namespace cmakeplus::pkg::json
