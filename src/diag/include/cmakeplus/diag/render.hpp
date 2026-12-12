// rustc-style rendering of diagnostics with source snippets.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <map>
#include <string>
#include <string_view>

namespace cmakeplus::diag {

// Holds the text of files that diagnostics may point into, so the renderer
// can print the offending line. Owned by the caller; no global state.
class SourceMap {
public:
    void add(std::string file, std::string text) { files_[std::move(file)] = std::move(text); }
    [[nodiscard]] const std::string* find(std::string_view file) const;

private:
    std::map<std::string, std::string, std::less<>> files_;
};

struct RenderOptions {
    bool color = false;
};

// Renders one diagnostic, e.g.
//
//   error[E0101]: unknown key 'include' in [target.game]
//     --> cmakeplus.toml:12:1
//      |
//   12 | include = ["x"]
//      | ^^^^^^^
//      = help: did you mean 'includes'?
//
// The result ends with a newline.
[[nodiscard]] std::string render(const Error& e, const SourceMap* sources = nullptr,
                                 const RenderOptions& opts = {});

[[nodiscard]] std::string_view severityName(Severity s) noexcept;

}  // namespace cmakeplus::diag
