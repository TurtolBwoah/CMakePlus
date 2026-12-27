#include <cmakeplus/exec/deploy.hpp>

#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <set>
#include <system_error>

namespace cmakeplus::exec {

namespace fs = std::filesystem;

namespace {

class Reader {
public:
    explicit Reader(std::string_view b) : b_(b) {}
    bool has(std::size_t off, std::size_t n) const { return off <= b_.size() && n <= b_.size() - off; }
    std::uint16_t u16(std::size_t off) const {
        std::uint16_t v = 0;
        if (has(off, 2)) std::memcpy(&v, b_.data() + off, 2);  // PE is little-endian, as are our hosts
        return v;
    }
    std::uint32_t u32(std::size_t off) const {
        std::uint32_t v = 0;
        if (has(off, 4)) std::memcpy(&v, b_.data() + off, 4);
        return v;
    }
    // NUL-terminated string at `off`, at most 512 bytes.
    std::string cstr(std::size_t off) const {
        std::string s;
        for (std::size_t i = off; i < b_.size() && s.size() < 512 && b_[i] != '\0'; ++i) s += b_[i];
        return s;
    }

private:
    std::string_view b_;
};

struct Section {
    std::uint32_t va = 0, vsize = 0, rawSize = 0, rawPtr = 0;
};

std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

}  // namespace

Result<PeImports> readPeImports(std::string_view bytes) {
    const Reader r(bytes);
    auto bad = [](std::string_view why) { return diag::fail("E4101", std::format("not a valid PE image: {}", why)); };
    if (!r.has(0, 64) || bytes[0] != 'M' || bytes[1] != 'Z') return bad("no MZ header");
    const std::uint32_t pe = r.u32(0x3C);
    if (!r.has(pe, 24) || std::memcmp(bytes.data() + pe, "PE\0\0", 4) != 0) return bad("no PE signature");
    const std::size_t coff = pe + 4;
    PeImports out;
    out.machine = r.u16(coff);
    const std::uint16_t nsec = r.u16(coff + 2);
    const std::uint16_t optSize = r.u16(coff + 16);
    const std::size_t opt = coff + 20;
    if (!r.has(opt, optSize) || optSize < 2) return bad("truncated optional header");
    const std::uint16_t magic = r.u16(opt);
    std::size_t dirs = 0, countOff = 0;
    if (magic == 0x10b) {
        countOff = opt + 92;
        dirs = opt + 96;
    } else if (magic == 0x20b) {
        countOff = opt + 108;
        dirs = opt + 112;
    } else {
        return bad("unknown optional header magic");
    }
    const std::uint32_t ndirs = r.u32(countOff);
    std::vector<Section> sections;
    const std::size_t secTable = opt + optSize;
    for (std::uint16_t i = 0; i < nsec; ++i) {
        const std::size_t s = secTable + i * 40u;
        if (!r.has(s, 40)) return bad("truncated section table");
        sections.push_back({r.u32(s + 12), r.u32(s + 8), r.u32(s + 16), r.u32(s + 20)});
    }
    auto toOffset = [&](std::uint32_t rva) -> std::optional<std::size_t> {
        for (const auto& s : sections) {
            const std::uint32_t size = std::max(s.vsize, s.rawSize);
            if (rva >= s.va && rva - s.va < size) {
                const std::size_t off = static_cast<std::size_t>(s.rawPtr) + (rva - s.va);
                if (rva - s.va < s.rawSize && r.has(off, 1)) return off;
                return std::nullopt;
            }
        }
        return std::nullopt;
    };
    auto dirEntry = [&](std::uint32_t index) -> std::pair<std::uint32_t, std::uint32_t> {
        if (index >= ndirs || !r.has(dirs + index * 8u, 8)) return {0, 0};
        return {r.u32(dirs + index * 8u), r.u32(dirs + index * 8u + 4)};
    };
    std::set<std::string> seen;
    auto add = [&](std::uint32_t nameRva) {
        if (auto off = toOffset(nameRva)) {
            std::string name = r.cstr(*off);
            if (!name.empty() && seen.insert(lower(name)).second) out.dlls.push_back(std::move(name));
        }
    };
    // Import directory (index 1): 20-byte descriptors, name RVA at +12, zero-terminated.
    if (auto [rva, size] = dirEntry(1); rva != 0) {
        if (auto off = toOffset(rva))
            for (std::size_t d = *off; r.has(d, 20) && out.dlls.size() < 4096; d += 20) {
                if (r.u32(d) == 0 && r.u32(d + 12) == 0 && r.u32(d + 16) == 0) break;
                add(r.u32(d + 12));
            }
    }
    // Delay-load directory (index 13): 32-byte descriptors, name RVA at +4.
    if (auto [rva, size] = dirEntry(13); rva != 0) {
        if (auto off = toOffset(rva))
            for (std::size_t d = *off; r.has(d, 32) && out.dlls.size() < 4096; d += 32) {
                if (r.u32(d + 4) == 0) break;
                add(r.u32(d + 4));
            }
    }
    return out;
}

namespace {

// Case-insensitive lookup of `name` in `dir` (Windows file names are
// case-insensitive; import tables often differ in case from the file).
std::optional<fs::path> findIn(const std::string& dir, const std::string& name,
                               std::map<std::string, std::map<std::string, fs::path>>& listing) {
    auto it = listing.find(dir);
    if (it == listing.end()) {
        std::map<std::string, fs::path> files;
        std::error_code ec;
        for (fs::directory_iterator d(platform::fromUtf8(dir), ec), end; !ec && d != end; d.increment(ec))
            if (d->is_regular_file(ec)) files.emplace(lower(platform::toUtf8(d->path().filename())), d->path());
        it = listing.emplace(dir, std::move(files)).first;
    }
    auto f = it->second.find(lower(name));
    if (f == it->second.end()) return std::nullopt;
    return f->second;
}

std::string depfileEscape(std::string_view p) {
    std::string out;
    for (const char c : p) {
        if (c == ' ' || c == '#' || c == '$') out += c == '$' ? '$' : '\\';
        out += c;
    }
    return out;
}

}  // namespace

Result<DeployResult> deployDlls(const std::string& image, const std::vector<std::string>& searchDirs,
                                const std::string& stamp, const std::string& depfile) {
    DeployResult res;
    const fs::path imagePath = platform::fromUtf8(image);
    const fs::path outDir = imagePath.parent_path();
    std::map<std::string, std::map<std::string, fs::path>> listing;
    std::set<std::string> done;  // lowercase DLL names already handled
    std::deque<fs::path> queue{imagePath};
    while (!queue.empty()) {
        const fs::path cur = queue.front();
        queue.pop_front();
        auto bytes = platform::readFile(cur);
        if (!bytes) return std::unexpected(bytes.error());
        auto imports = readPeImports(*bytes);
        if (!imports) {
            auto e = imports.error();
            e.withNote(std::format("while scanning {}", platform::toUtf8(cur)));
            return std::unexpected(std::move(e));
        }
        for (const auto& dll : imports->dlls) {
            if (!done.insert(lower(dll)).second) continue;
            std::optional<fs::path> src;
            for (const auto& d : searchDirs)
                if ((src = findIn(d, dll, listing))) break;
            if (!src) continue;  // a system DLL, or one the loader finds elsewhere
            const fs::path dst = outDir / src->filename();
            auto content = platform::readFile(*src);
            if (!content) return std::unexpected(content.error());
            auto existing = platform::readFile(dst);
            if (!existing || *existing != *content) {
                if (auto w = platform::atomicWrite(dst, *content); !w) return std::unexpected(w.error());
                res.copied.push_back(platform::toUtf8(*src));
            }
            res.deployed.push_back(platform::toUtf8(*src));
            queue.push_back(*src);
        }
    }
    std::string list;
    for (const auto& d : res.deployed) list += d + "\n";
    if (auto w = platform::writeIfChanged(platform::fromUtf8(stamp), list); !w) return std::unexpected(w.error());
    std::string dep = depfileEscape(stamp) + ":";
    for (const auto& d : res.deployed) dep += " \\\n  " + depfileEscape(d);
    dep += "\n";
    if (auto w = platform::atomicWrite(platform::fromUtf8(depfile), dep); !w) return std::unexpected(w.error());
    return res;
}

std::optional<std::string> elfInterface(std::string_view d, std::vector<std::string>* undefined) {
    auto u = [&](std::size_t off, std::size_t n) -> std::optional<std::uint64_t> {
        if (off > d.size() || n > d.size() - off) return std::nullopt;
        std::uint64_t v = 0;
        for (std::size_t i = n; i-- > 0;) v = (v << 8) | static_cast<unsigned char>(d[off + i]);
        return v;
    };
    if (d.size() < 64 || d.substr(0, 4) != "\x7f" "ELF" || d[4] != 2 || d[5] != 1) return std::nullopt;
    const auto shoff = u(0x28, 8), shentsize = u(0x3A, 2), shnum = u(0x3C, 2);
    if (!shoff || !shentsize || !shnum || *shentsize < 64) return std::nullopt;
    auto section = [&](std::uint64_t i, std::size_t field, std::size_t n) {
        return u(static_cast<std::size_t>(*shoff + i * *shentsize + field), n);
    };
    std::vector<std::string> syms;
    for (std::uint64_t i = 0; i < *shnum; ++i) {
        if (section(i, 4, 4) != 11u) continue;  // SHT_DYNSYM
        const auto off = section(i, 0x18, 8), size = section(i, 0x20, 8), link = section(i, 0x28, 4),
                   entsize = section(i, 0x38, 8);
        if (!off || !size || !link || !entsize || *entsize < 24 || *link >= *shnum) return std::nullopt;
        const auto strOff = section(*link, 0x18, 8), strSize = section(*link, 0x20, 8);
        if (!strOff || !strSize || *strOff > d.size() || *strSize > d.size() - *strOff) return std::nullopt;
        const std::string_view strtab = d.substr(static_cast<std::size_t>(*strOff), static_cast<std::size_t>(*strSize));
        for (std::uint64_t at = *off; at + 24 <= *off + *size; at += *entsize) {
            const auto name = u(static_cast<std::size_t>(at), 4), info = u(static_cast<std::size_t>(at + 4), 1),
                       other = u(static_cast<std::size_t>(at + 5), 1), shndx = u(static_cast<std::size_t>(at + 6), 2),
                       symSize = u(static_cast<std::size_t>(at + 16), 8);
            if (!name || !info || !other || !shndx || !symSize) return std::nullopt;
            const unsigned bind = static_cast<unsigned>(*info >> 4), vis = static_cast<unsigned>(*other & 3);
            if (undefined && *shndx == 0 && bind == 1 && *name < strtab.size())
                undefined->emplace_back(strtab.substr(static_cast<std::size_t>(*name), strtab.find('\0', static_cast<std::size_t>(*name)) - *name));
            if (*shndx == 0 || (bind != 1 && bind != 2) || (vis != 0 && vis != 3) || *name >= strtab.size()) continue;
            const auto end = strtab.find('\0', static_cast<std::size_t>(*name));
            syms.push_back(std::format("{} {} {} {}", strtab.substr(static_cast<std::size_t>(*name), end - *name),
                                       *info & 0xF, bind, *symSize));
        }
    }
    std::ranges::sort(syms);
    std::string out;
    for (const auto& s : syms) out += s + "\n";
    return out;
}

Result<void> writeElfInterface(const std::string& so, const std::string& out) {
    auto bytes = platform::readFile(platform::fromUtf8(so));
    if (!bytes) return std::unexpected(bytes.error());
    auto text = elfInterface(*bytes);
    if (!text) text = "hash " + fp::hashBytes(*bytes).hex() + "\n";  // unreadable: any change counts
    if (auto old = platform::readFile(platform::fromUtf8(out)); old && *old == *text) return {};
    return platform::atomicWrite(platform::fromUtf8(out), *text);
}

}  // namespace cmakeplus::exec
