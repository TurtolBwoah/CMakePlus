// What an edit of a C or C++ header can change in the files that include it.
//
// A header is split into its declarations. The old and the new text are
// compared by them, and the result names what the edit touched: a source that
// never says one of those names, nor the name of something that says it, gets
// the same code from both. No compiler is asked, so this works for all of them.
//
// Everything errs on the side of "it can change everything": a construct that
// is not understood, preprocessor conditions, operators, specializations of
// unnamed things, `using namespace`, and so on.
#pragma once

#include <cmakeplus/fp/tokens.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::fp {

using Words = std::set<std::string, std::less<>>;

// Macros of all files a set of compiles reads, by what their text can do.
struct Macros {
    bool assertsOff = false;  // every compile defines NDEBUG
    Words positional;         // __LINE__ and the like: a moved use changes code
    Words positionalValue;    // the same, other than through assert(), whose value is void
    Words unusual;            // attributes that emit or place code whether it is used or not
    Words hiding;             // always_inline: a used function without a symbol
    Words constant;           // constexpr or a deduced type: a body matters to who only names the function

    // Collects from the `#define` lines of a file.
    void read(std::string_view text);
    void merge(Macros&& other);
    // After the last read(): follows macros that use macros.
    void close();
    // After close(): the words that a file gives to the macros that paste (##).
    using Uses = std::map<std::string, Words, std::less<>>;
    void readUses(std::string_view text, Uses& found) const;
    void addUses(const Uses& uses);
    // Adds the macros whose ## could make this name.
    void makersOf(std::string_view name, Words& makers) const { pasted(name, 0, &makers); }

private:
    struct Piece {
        std::string text;
        bool parameter;
    };
    struct Text {
        std::string name;
        std::vector<std::string> words;
        std::vector<std::vector<Piece>> chains;  // a ## b ## c
    };
    std::vector<Text> text_;
    std::map<std::string, std::vector<std::string>, std::less<>> users_;  // macro -> the macros that use it
    Words pasting_;  // macros with ##, and those that use them
    Uses given_;

    bool pasted(std::string_view name, int depth, Words* makers) const;
};

// A function body.
struct Body {
    std::size_t first = 0, last = 0;  // tokens, braces included
    std::string name;                 // of the function
    std::string scope;                // its class, or empty
    bool special = false;             // constructor, destructor, operator: `name` says nothing
    bool constant = false;            // constexpr or a deduced return type: matters without being called
    bool hidden = false;              // always_inline and other cases where a use leaves no symbol
    bool emitted = false;             // not inline: made without being called
};

struct Decl {
    enum class Kind : std::uint8_t {
        Fixed,  // preprocessor conditions, includes: part of the frame
        Scope,  // the start or end of a namespace; `names` are its parts
        Named,  // only matters to who uses one of `names`
        Inert,  // makes no code and nothing can use it (static_assert)
        Root,   // may matter to every reader
    };
    Kind kind = Kind::Root;
    std::size_t first = 0, last = 0;  // tokens
    std::string context;              // namespaces and conditions around it
    std::vector<std::string> names;
    std::vector<Body> bodies;
};

struct Header {
    std::vector<Token> tokens;
    std::vector<Decl> decls;
};
// It refers to `text`. nullopt when that does not have the shape of a header.
[[nodiscard]] std::optional<Header> parseHeader(std::string_view text);

// Whether a header protects itself against a second inclusion.
[[nodiscard]] bool guarded(const Header& h);

struct HeaderEdit {
    std::string everything;       // why every reader may change; empty: only the following
    Words names;                  // who uses one of these may change
    std::vector<Body> bodies;     // changed function bodies (their token range is meaningless)
    Words added;                  // the words of new text
    std::vector<std::string> includes;  // `<a>` or `"a"`, new or gone: nothing to who read that file before this one
    bool tokensChanged = false;   // not just moved
    // Per line of the old text, the line its tokens are on now; 0 when they
    // are gone, went to several lines or changed their column.
    std::vector<std::uint32_t> lines;
};
[[nodiscard]] HeaderEdit compareHeaders(const Header& before, const Header& after, const Macros& macros);

// The names of `h` that depend on one of `names` (added to it, transitively
// within the header; true: there were new ones). `root`: something that may
// matter to every reader uses one.
bool spread(const Header& h, Words& names, bool& root);

// Whether one of the words of `text` (comments included) is in `words`.
[[nodiscard]] bool saysAny(std::string_view text, const Words& words);
// The same without comments.
[[nodiscard]] bool usesAny(std::string_view text, const Words& words);
// Adds those of `words` that `text` has to `found`.
void wordsIn(std::string_view text, const Words& words, Words& found);

}  // namespace cmakeplus::fp
