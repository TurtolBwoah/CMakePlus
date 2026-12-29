// Token-position hashing for pre-compile cutoff (Doc 19 P3).
//
// The hash covers every C/C++ preprocessing token of a file together with
// its physical line and byte column; comments and whitespace only count
// through the positions of the tokens after them. Two files with the same
// hash give the compiler the same token stream at the same positions, so
// the same object: a comment edit that moves no token cannot change it.
//
// The lexer errs on the side of hashing more: wherever a compiler could see
// a literal or a header name, the text is hashed as a token, so it never
// takes code for a comment. It gives up (nullopt) on input it cannot lex
// with certainty: unterminated block comments or raw strings, trigraphs.
#pragma once

#include <windhover/fp/hash.hpp>

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace windhover::fp {

struct TokenHash {
    Hash256 hash;
    // The file uses __TIMESTAMP__, which expands to its modification time:
    // then even a comment edit changes the object.
    bool usesTimestamp = false;
};

[[nodiscard]] std::optional<TokenHash> tokenPositionHash(std::string_view text);

// The tokens themselves; punctuation comes one character at a time.
struct Token {
    std::string_view text;  // in the lexed text
    std::uint32_t line, col;
    bool first;  // of its line, line splices and comments joined
    bool word;   // an identifier or keyword
};
// nullopt also when a line splice cuts an identifier in two.
[[nodiscard]] std::optional<std::vector<Token>> tokenize(std::string_view text);

}  // namespace windhover::fp
