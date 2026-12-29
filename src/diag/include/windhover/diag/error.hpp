// Structured diagnostics: the error value type used across Windhover.
#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::diag {

// A position in a user-visible text file (usually a manifest). Lines and
// columns are 1-based; 0 means "unknown". `length` is the number of columns
// the caret underline covers (0 or 1 renders a single caret).
struct SourceLoc {
    std::string file;
    std::uint32_t line = 0;
    std::uint32_t col = 0;
    std::uint32_t length = 0;

    [[nodiscard]] bool valid() const noexcept { return !file.empty() && line > 0; }
};

enum class Severity : std::uint8_t { Error, Warning, Note };

// One diagnostic. `code` is a stable identifier such as "E0101" or "W0301"
// (Doc 10 §10.5); an empty code is allowed for internal or I/O errors.
struct Error {
    Severity severity = Severity::Error;
    std::string code;
    std::string message;
    std::optional<SourceLoc> loc;
    std::string label;               // text printed next to the caret
    std::vector<std::string> notes;  // "= note: ..."
    std::vector<std::string> help;   // "= help: ..."

    Error& withLoc(SourceLoc l) & { loc = std::move(l); return *this; }
    Error&& withLoc(SourceLoc l) && { loc = std::move(l); return std::move(*this); }
    Error& withNote(std::string n) & { notes.push_back(std::move(n)); return *this; }
    Error&& withNote(std::string n) && { notes.push_back(std::move(n)); return std::move(*this); }
    Error& withHelp(std::string h) & { help.push_back(std::move(h)); return *this; }
    Error&& withHelp(std::string h) && { help.push_back(std::move(h)); return std::move(*this); }
    Error& withLabel(std::string s) & { label = std::move(s); return *this; }
    Error&& withLabel(std::string s) && { label = std::move(s); return std::move(*this); }
};

template <class T>
using Result = std::expected<T, Error>;

using Unexpected = std::unexpected<Error>;

[[nodiscard]] Error makeError(std::string code, std::string message);
[[nodiscard]] Error makeWarning(std::string code, std::string message);

// Shorthand for `return std::unexpected(makeError(...))`.
[[nodiscard]] inline Unexpected fail(std::string code, std::string message) {
    return std::unexpected(makeError(std::move(code), std::move(message)));
}
[[nodiscard]] inline Unexpected fail(Error e) { return std::unexpected(std::move(e)); }

// A collection of diagnostics, for phases that report every problem rather
// than stopping at the first (manifest validation).
class Diagnostics {
public:
    void add(Error e) { items_.push_back(std::move(e)); }
    [[nodiscard]] bool hasErrors() const noexcept;
    [[nodiscard]] const std::vector<Error>& items() const noexcept { return items_; }
    [[nodiscard]] std::vector<Error> take() noexcept { return std::move(items_); }
    void append(const Diagnostics& other) {
        items_.insert(items_.end(), other.items_.begin(), other.items_.end());
    }

private:
    std::vector<Error> items_;
};

// Suggests the candidate closest to `word` by edit distance, if it is close
// enough to be a plausible typo ("did you mean ...?").
[[nodiscard]] std::optional<std::string> didYouMean(std::string_view word,
                                                    const std::vector<std::string>& candidates);

[[nodiscard]] std::size_t editDistance(std::string_view a, std::string_view b);

}  // namespace windhover::diag
