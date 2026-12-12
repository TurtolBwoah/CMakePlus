#include <cmakeplus/fp/path.hpp>

#include <cctype>

namespace cmakeplus::fp {

namespace {

bool isSep(char c) { return c == '/' || c == '\\'; }

bool isDriveLetter(std::string_view p) {
    return p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':';
}

// Splits off the root: "" (relative), "/", "C:/", "C:" (drive-relative),
// "//server/share/". Returns the root in normalized form and its length in `p`.
std::pair<std::string, std::size_t> splitRoot(std::string_view p) {
    if (p.size() >= 2 && isSep(p[0]) && isSep(p[1]) && !(p.size() > 2 && isSep(p[2]))) {
        // UNC: //server/share/
        std::size_t i = 2;
        std::string root = "//";
        for (int part = 0; part < 2 && i < p.size(); ++part) {
            while (i < p.size() && !isSep(p[i])) root += p[i++];
            root += '/';
            while (i < p.size() && isSep(p[i])) ++i;
        }
        return {root, i};
    }
    if (isDriveLetter(p)) {
        std::string root(p.substr(0, 2));
        if (p.size() >= 3 && isSep(p[2])) return {root + "/", 3};
        return {root, 2};
    }
    if (!p.empty() && isSep(p[0])) return {"/", 1};
    return {"", 0};
}

}  // namespace

bool isAbsolutePath(std::string_view path) noexcept {
    if (path.empty()) return false;
    if (isSep(path[0])) return true;
    return isDriveLetter(path) && path.size() >= 3 && isSep(path[2]);
}

std::string normalizePath(std::string_view path) {
    auto [root, rootLen] = splitRoot(path);
    std::vector<std::string_view> parts;
    std::string_view rest = path.substr(rootLen);
    std::size_t i = 0;
    while (i <= rest.size()) {
        std::size_t j = i;
        while (j < rest.size() && !isSep(rest[j])) ++j;
        std::string_view seg = rest.substr(i, j - i);
        if (seg.empty() || seg == ".") {
            // skip
        } else if (seg == "..") {
            if (!parts.empty() && parts.back() != "..")
                parts.pop_back();
            else if (root.empty())
                parts.push_back(seg);  // relative path keeps leading ".."
            // above a root: dropped
        } else {
            parts.push_back(seg);
        }
        if (j >= rest.size()) break;
        i = j + 1;
    }
    std::string out = root;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k) out += '/';
        out += parts[k];
    }
    if (out.empty()) return ".";
    return out;
}

std::string joinPath(std::string_view base, std::string_view rel) {
    if (isAbsolutePath(rel) || base.empty()) return normalizePath(rel);
    std::string s(base);
    s += '/';
    s += rel;
    return normalizePath(s);
}

std::string asciiLower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string relativeTo(std::string_view path, std::string_view base, bool caseInsensitive) {
    std::string p = normalizePath(path);
    std::string b = normalizePath(base);
    if (b == ".") return p;
    const std::string pc = caseInsensitive ? asciiLower(p) : p;
    const std::string bc = caseInsensitive ? asciiLower(b) : b;
    if (pc == bc) return ".";
    std::string prefix = bc;
    if (!prefix.ends_with('/')) prefix += '/';
    if (pc.starts_with(prefix)) return p.substr(prefix.size());
    return p;
}

std::string PathTable::key(std::string_view normalized) const {
    return caseInsensitive_ ? asciiLower(normalized) : std::string(normalized);
}

PathId PathTable::intern(std::string_view path) {
    std::string n = normalizePath(path);
    std::string k = key(n);
    auto [it, inserted] = index_.try_emplace(std::move(k), static_cast<std::uint32_t>(paths_.size()));
    if (inserted) paths_.push_back(std::move(n));
    return PathId{it->second};
}

PathId PathTable::find(std::string_view path) const {
    auto it = index_.find(key(normalizePath(path)));
    return it == index_.end() ? PathId{} : PathId{it->second};
}

std::string mapRoot(std::string_view text, std::string_view root, std::string_view token) {
    if (root.empty()) return std::string(text);
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (true) {
        const std::size_t at = text.find(root, pos);
        if (at == std::string_view::npos) break;
        const std::size_t end = at + root.size();
        const char next = end < text.size() ? text[end] : '\0';
        if (next == '\0' || next == '/' || next == '\\' || next == '=' || next == '"' || next == ' ' || next == '\n' ||
            next == '\t' || next == '\r') {
            out.append(text.substr(pos, at - pos));
            out.append(token);
        } else {
            out.append(text.substr(pos, end - pos));
        }
        pos = end;
    }
    out.append(text.substr(pos));
    return out;
}

}  // namespace cmakeplus::fp
