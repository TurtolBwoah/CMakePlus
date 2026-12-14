#include <cmakeplus/diag/error.hpp>

#include <algorithm>
#include <cctype>
#include <numeric>

namespace cmakeplus::diag {

Error makeError(std::string code, std::string message) {
    Error e;
    e.severity = Severity::Error;
    e.code = std::move(code);
    e.message = std::move(message);
    return e;
}

Error makeWarning(std::string code, std::string message) {
    Error e = makeError(std::move(code), std::move(message));
    e.severity = Severity::Warning;
    return e;
}

bool Diagnostics::hasErrors() const noexcept {
    return std::ranges::any_of(items_, [](const Error& e) { return e.severity == Severity::Error; });
}

std::size_t editDistance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> prev(b.size() + 1), cur(b.size() + 1);
    std::iota(prev.begin(), prev.end(), std::size_t{0});
    for (std::size_t i = 1; i <= a.size(); ++i) {
        cur[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const auto ca = static_cast<unsigned char>(a[i - 1]);
            const auto cb = static_cast<unsigned char>(b[j - 1]);
            const std::size_t subst = prev[j - 1] + (std::tolower(ca) == std::tolower(cb) ? 0 : 1);
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, subst});
        }
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

std::optional<std::string> didYouMean(std::string_view word,
                                      const std::vector<std::string>& candidates) {
    std::optional<std::string> best;
    std::size_t bestDist = 0;
    for (const auto& c : candidates) {
        const std::size_t d = editDistance(word, c);
        if (!best || d < bestDist) {
            best = c;
            bestDist = d;
        }
    }
    if (!best) return std::nullopt;
    // Accept up to a third of the word's length (at least 1, at most 3) as typos.
    const std::size_t limit = std::clamp<std::size_t>(word.size() / 3, 1, 3);
    if (bestDist == 0 || bestDist > limit) return std::nullopt;
    return best;
}

}  // namespace cmakeplus::diag
