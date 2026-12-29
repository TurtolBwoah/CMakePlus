// Private to the manifest module: the syntax tree of a windhover.build script.
#pragma once

#include <windhover/diag/error.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::manifest::script {

// A position in one of the files the interpreter has read.
struct Pos {
    std::uint32_t file = 0, line = 0, col = 0, len = 0;
};

// Stops a script at its first error. It never leaves the manifest module:
// runScript catches it and returns the diag::Error (docs/design/adr-010).
struct ScriptError {
    diag::Error error;
};

enum class Op : std::uint8_t { None, Or, And, Not, Eq, Ne, Lt, Le, Gt, Ge, In, NotIn, Add, Sub, Mul, Div, Mod, Neg };

enum class NodeKind : std::uint8_t {
    // Expressions
    Null, Bool, Int, Str,
    Interpolate,    // kids: the pieces of a "..." string
    Name,           // text
    List,           // kids
    Comprehension,  // names: 1 or 2 variables; kids: element, iterated value, [condition]
    Dict,           // names: keys; kids: values
    Unary, Binary,  // op, kids
    Ternary,        // kids: condition, value if true, value if false
    Call,           // text: function; names: argument names ("" = by position); kids: arguments
    CallBlock,      // kids: Call, Body
    Member,         // kids: object; text: key
    Index,          // kids: object, key
    // Statements
    Let,     // text, kids: value
    Fn,      // text; names: parameters; kids: a default (or nullptr) per parameter, then the Body
    If,      // kids: condition, Body, condition, Body, ..., [else Body]
    For,     // names: 1 or 2 variables; kids: iterated value, Body
    While,   // kids: condition, Body
    Return,  // kids: [value]
    Break, Continue,
    Assign,     // op: None, Add (+=) or Sub (-=); kids: place, value
    Configure,  // `place { ... }`: kids: place, Body
    Body,       // kids: statements; an expression statement is the expression itself
};

struct Node {
    NodeKind kind;
    Pos pos;
    Op op = Op::None;
    std::int64_t number = 0;  // Int, Bool
    std::string text;
    std::vector<std::string> names;
    std::vector<Pos> namePos;  // of `names`
    std::vector<std::unique_ptr<Node>> kids;
};
using NodePtr = std::unique_ptr<Node>;

// Parses a whole script into a Body. `file` goes into every Pos, and `display`
// names the file in errors. Throws ScriptError.
[[nodiscard]] NodePtr parseScript(std::string_view text, std::uint32_t file, const std::string& display);

}  // namespace windhover::manifest::script
