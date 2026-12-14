#include <cmakeplus/model/std_headers.hpp>

#include <algorithm>
#include <array>

namespace cmakeplus::model {

namespace {

// C++23 standard library headers (N4950 [headers] tables 24 and 25), sorted.
constexpr std::array<std::string_view, 107> kHeaders{
    "algorithm", "any", "array", "atomic", "barrier", "bit", "bitset", "cassert", "cctype", "cerrno",
    "cfenv", "cfloat", "charconv", "chrono", "cinttypes", "climits", "clocale", "cmath", "codecvt", "compare",
    "complex", "concepts", "condition_variable", "coroutine", "csetjmp", "csignal", "cstdarg", "cstddef",
    "cstdint", "cstdio", "cstdlib", "cstring", "ctime", "cuchar", "cwchar", "cwctype", "deque", "exception",
    "execution", "expected", "filesystem", "flat_map", "flat_set", "format", "forward_list", "fstream",
    "functional", "future", "generator", "initializer_list", "iomanip", "ios", "iosfwd", "iostream", "istream",
    "iterator", "latch", "limits", "list", "locale", "map", "mdspan", "memory", "memory_resource", "mutex",
    "new", "numbers", "numeric", "optional", "ostream", "print", "queue", "random", "ranges", "ratio", "regex",
    "scoped_allocator", "semaphore", "set", "shared_mutex", "source_location", "span", "spanstream", "sstream",
    "stack", "stacktrace", "stdexcept", "stdfloat", "stop_token", "streambuf", "string", "string_view",
    "strstream", "syncstream", "system_error", "thread", "tuple", "type_traits", "typeindex", "typeinfo",
    "unordered_map", "unordered_set", "utility", "valarray", "variant", "vector", "version"};

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

struct Directive {
    int line;
    std::string_view text;  // after '#', trimmed
};

// Preprocessor directives outside block comments, one per physical line
// (continuations are not joined; a continued directive's first line is enough).
std::vector<Directive> directives(std::string_view text) {
    std::vector<Directive> out;
    bool inComment = false;
    int lineNo = 0;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        ++lineNo;
        pos = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        std::string_view rest = line;
        while (!rest.empty()) {
            if (inComment) {
                const auto end = rest.find("*/");
                if (end == std::string_view::npos) { rest = {}; break; }
                rest.remove_prefix(end + 2);
                inComment = false;
                continue;
            }
            rest = trim(rest);
            if (rest.starts_with("/*")) {
                inComment = true;
                rest.remove_prefix(2);
                continue;
            }
            break;
        }
        if (rest.starts_with("#")) {
            out.push_back({lineNo, trim(rest.substr(1))});
        }
        // A block comment opened later on a code line.
        for (std::size_t i = 0; i + 1 < rest.size(); ++i) {
            if (rest[i] == '/' && rest[i + 1] == '/') break;
            if (rest[i] == '/' && rest[i + 1] == '*') {
                const auto end = rest.find("*/", i + 2);
                if (end == std::string_view::npos) { inComment = true; break; }
                i = end + 1;
            }
        }
    }
    return out;
}

// The header of an `include <x>` directive, or "".
std::string_view angleInclude(std::string_view d) {
    if (!d.starts_with("include")) return {};
    d = trim(d.substr(7));
    if (!d.starts_with('<')) return {};
    const auto close = d.find('>');
    if (close == std::string_view::npos) return {};
    return trim(d.substr(1, close - 1));
}

}  // namespace

bool isStandardHeader(std::string_view name) noexcept {
    return std::ranges::binary_search(kHeaders, name);
}

std::vector<std::string> standardIncludes(std::string_view text) {
    std::vector<std::string> out;
    for (const auto& d : directives(text)) {
        const auto h = angleInclude(d.text);
        if (!h.empty() && isStandardHeader(h) && std::ranges::find(out, h) == out.end()) out.emplace_back(h);
    }
    return out;
}

std::vector<StdPchHazard> stdPchHazards(std::string_view text) {
    const auto ds = directives(text);
    std::size_t last = ds.size();
    for (std::size_t i = ds.size(); i-- > 0;) {
        const auto h = angleInclude(ds[i].text);
        if (!h.empty() && isStandardHeader(h)) { last = i; break; }
    }
    std::vector<StdPchHazard> out;
    if (last == ds.size()) return out;
    for (std::size_t i = 0; i < last; ++i) {
        const auto t = ds[i].text;
        if (!(t.starts_with("define") || t.starts_with("undef") || t.starts_with("pragma pack"))) continue;
        // The standard include this directive precedes (the next one).
        std::string header;
        for (std::size_t j = i + 1; j <= last; ++j)
            if (const auto h = angleInclude(ds[j].text); !h.empty() && isStandardHeader(h)) { header = h; break; }
        out.push_back({ds[i].line, "#" + std::string(t), header});
    }
    return out;
}

}  // namespace cmakeplus::model
