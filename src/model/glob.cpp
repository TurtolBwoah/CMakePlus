#include <cmakeplus/model/glob.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <set>
#include <span>

namespace cmakeplus::model {

namespace {

char fold(char c, bool ci) { return ci && c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Matches one path segment against one pattern segment (no '/').
bool matchSegment(std::string_view p, std::string_view s, bool ci) {
    std::size_t pi = 0, si = 0, starP = std::string_view::npos, starS = 0;
    while (si < s.size()) {
        if (pi < p.size() && (p[pi] == '?' || fold(p[pi], ci) == fold(s[si], ci))) {
            ++pi;
            ++si;
        } else if (pi < p.size() && p[pi] == '*') {
            starP = pi++;
            starS = si;
        } else if (starP != std::string_view::npos) {
            pi = starP + 1;
            si = ++starS;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> out;
    while (!s.empty()) {
        auto slash = s.find('/');
        std::string_view seg = s.substr(0, slash);
        if (!seg.empty()) out.push_back(seg);
        if (slash == std::string_view::npos) break;
        s.remove_prefix(slash + 1);
    }
    return out;
}

bool matchSegments(std::span<const std::string_view> pat, std::span<const std::string_view> path, bool ci) {
    if (pat.empty()) return path.empty();
    if (pat.front() == "**") {
        // '**' consumes zero or more segments.
        for (std::size_t k = 0; k <= path.size(); ++k)
            if (matchSegments(pat.subspan(1), path.subspan(k), ci)) return true;
        return false;
    }
    if (path.empty()) return false;
    if (!matchSegment(pat.front(), path.front(), ci)) return false;
    return matchSegments(pat.subspan(1), path.subspan(1), ci);
}

}  // namespace

bool hasGlobChars(std::string_view pattern) noexcept {
    return pattern.find_first_of("*?[") != std::string_view::npos;
}

bool globMatch(std::string_view pattern, std::string_view path, bool caseInsensitive) {
    const auto p = split(pattern);
    const auto s = split(path);
    return matchSegments(p, s, caseInsensitive);
}

bool isDefaultExcluded(std::string_view n) noexcept {
    if (n.empty()) return true;
    if (n.back() == '~') return true;
    if (n.starts_with(".#")) return true;
    if (n.size() >= 2 && n.front() == '#' && n.back() == '#') return true;
    if (n.ends_with(".swp") || n.ends_with(".swo") || n.ends_with(".swx")) return true;
    if (n == ".DS_Store" || n == "4913" || n == "Thumbs.db") return true;
    return false;
}

GlobResult expandGlob(const std::filesystem::path& base, std::string_view rawPattern, const GlobOptions& opts) {
    GlobResult result;
    const std::string pattern = fp::normalizePath(rawPattern);
    if (!hasGlobChars(pattern)) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(base / platform::fromUtf8(pattern), ec))
            result.files.push_back(pattern);
        return result;
    }
    // Walk from the longest literal directory prefix.
    const auto segs = split(pattern);
    std::string prefix;
    std::size_t firstGlob = 0;
    for (; firstGlob < segs.size(); ++firstGlob) {
        if (hasGlobChars(segs[firstGlob])) break;
        if (!prefix.empty()) prefix += '/';
        prefix += segs[firstGlob];
    }
    const bool recursive = std::ranges::find(segs, std::string_view("**")) != segs.end();
    const std::filesystem::path root = prefix.empty() ? base : base / platform::fromUtf8(prefix);
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) return result;

    std::set<std::string> files;
    std::vector<std::string> dirs;
    // Iterative DFS so we can prune directories.
    std::vector<std::filesystem::path> stack{root};
    while (!stack.empty()) {
        const std::filesystem::path dir = std::move(stack.back());
        stack.pop_back();
        dirs.push_back(fp::relativeTo(platform::toUtf8(dir), platform::toUtf8(base), opts.caseInsensitive));
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
        if (ec) continue;
        for (const auto& entry : it) {
            const std::string name = platform::toUtf8(entry.path().filename());
            const std::string rel =
                fp::relativeTo(platform::toUtf8(entry.path()), platform::toUtf8(base), opts.caseInsensitive);
            std::error_code ec2;
            if (entry.is_directory(ec2)) {
                if (!recursive) {
                    // Non-recursive patterns may still have literal/glob dir segments
                    // after the first glob (src/*/x.cpp); descend while depth allows.
                    const auto depth = split(rel).size();
                    if (depth >= segs.size()) continue;
                }
                if (name.starts_with('.')) continue;
                const bool topLevel = rel.find('/') == std::string::npos;
                if (topLevel && std::ranges::find(opts.skipDirs, name) != opts.skipDirs.end()) continue;
                stack.push_back(entry.path());
            } else if (entry.is_regular_file(ec2)) {
                if (isDefaultExcluded(name)) continue;
                if (globMatch(pattern, rel, opts.caseInsensitive)) files.insert(rel);
            }
        }
    }
    result.files.assign(files.begin(), files.end());
    std::ranges::sort(dirs);
    result.directories = std::move(dirs);
    return result;
}

}  // namespace cmakeplus::model
