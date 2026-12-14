#include <cmakeplus/pkg/compat.hpp>

#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <sstream>

namespace cmakeplus::pkg {

namespace {

std::uint16_t u16(std::string_view b, std::size_t off) {
    std::uint16_t v = 0;
    if (off <= b.size() && b.size() - off >= 2) std::memcpy(&v, b.data() + off, 2);
    return v;
}
std::uint32_t u32(std::string_view b, std::size_t off) {
    std::uint32_t v = 0;
    if (off <= b.size() && b.size() - off >= 4) std::memcpy(&v, b.data() + off, 4);
    return v;
}

// ANON_OBJECT_HEADER_BIGOBJ class id {D1BAA1C7-BAEE-4BA9-AF20-FAF66AA4DCB8}.
constexpr std::array<unsigned char, 16> kBigObjClassId{0xC7, 0xA1, 0xBA, 0xD1, 0xEE, 0xBA, 0xA9, 0x4B,
                                                       0xAF, 0x20, 0xFA, 0xF6, 0x6A, 0xA4, 0xDC, 0xB8};

void addUnique(std::vector<std::string>& v, std::string s) {
    if (std::ranges::find(v, s) == v.end()) v.push_back(std::move(s));
}

// One archive member or a standalone object.
void scanObject(std::string_view o, LibInfo& info, bool& sawCode) {
    if (o.size() < 20) return;
    std::size_t sectionTable = 0;
    std::uint32_t nsec = 0;
    std::uint16_t machine = 0;
    if (u16(o, 0) == 0 && u16(o, 2) == 0xFFFF) {
        const std::uint16_t version = u16(o, 4);
        if (version == 0) return;  // short import object (import library member)
        if (version >= 2 && o.size() >= 56 && std::memcmp(o.data() + 12, kBigObjClassId.data(), 16) == 0) {
            machine = u16(o, 6);  // /bigobj object
            nsec = u32(o, 44);
            sectionTable = 56;
        } else {
            info.ltcg = true;  // an LTCG (/GL) object: IL, no sections to read
            sawCode = true;
            if (const std::uint16_t m = u16(o, 6); m && std::ranges::find(info.machines, m) == info.machines.end())
                info.machines.push_back(m);
            return;
        }
    } else {
        machine = u16(o, 0);
        nsec = u16(o, 2);
        sectionTable = 20 + u16(o, 16);
    }
    sawCode = true;
    if (machine && std::ranges::find(info.machines, machine) == info.machines.end()) info.machines.push_back(machine);
    for (std::uint32_t i = 0; i < nsec && i < 65536; ++i) {
        const std::size_t s = sectionTable + i * 40u;
        if (s > o.size() || o.size() - s < 40) break;
        if (std::string_view(o.data() + s, 8).substr(0, 8) != std::string_view(".drectve", 8)) continue;
        const std::uint32_t size = u32(o, s + 16), ptr = u32(o, s + 20);
        if (ptr > o.size() || o.size() - ptr < size) continue;
        for (const auto& [k, v] : failIfMismatch(o.substr(ptr, size))) {
            if (k == "RuntimeLibrary") addUnique(info.runtimes, v);
            else if (k == "_ITERATOR_DEBUG_LEVEL") addUnique(info.iteratorDebugLevels, v);
        }
    }
}

std::uint64_t decimal(std::string_view s) {
    std::uint64_t v = 0;
    for (const char c : s) {
        if (c == ' ') break;
        if (c < '0' || c > '9') return UINT64_MAX;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
        if (v > (1ull << 40)) return UINT64_MAX;
    }
    return v;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> failIfMismatch(std::string_view d) {
    std::vector<std::pair<std::string, std::string>> out;
    if (d.starts_with("\xEF\xBB\xBF")) d.remove_prefix(3);
    constexpr std::string_view kKey = "/FAILIFMISMATCH:";
    std::size_t pos = 0;
    while ((pos = d.find(kKey, pos)) != std::string_view::npos) {
        pos += kKey.size();
        std::string_view rest = d.substr(pos);
        std::string_view value;
        if (rest.starts_with('"')) {
            const auto end = rest.find('"', 1);
            value = rest.substr(1, end == std::string_view::npos ? std::string_view::npos : end - 1);
        } else {
            value = rest.substr(0, rest.find_first_of(" \t\r\n"));
        }
        const auto eq = value.find('=');
        if (eq != std::string_view::npos) out.emplace_back(std::string(value.substr(0, eq)), std::string(value.substr(eq + 1)));
        pos += value.size();
    }
    return out;
}

diag::Result<LibInfo> readLibInfo(std::string_view b) {
    LibInfo info;
    bool sawCode = false;
    if (b.starts_with("!<arch>\n")) {
        std::size_t p = 8;
        while (p < b.size()) {
            if (b.size() - p < 60) return diag::fail("E3200", "truncated archive member header");
            const std::string_view hdr = b.substr(p, 60);
            if (hdr.substr(58, 2) != "`\n") return diag::fail("E3200", "bad archive member header");
            const std::uint64_t size = decimal(hdr.substr(48, 10));
            if (size == UINT64_MAX || size > b.size() - p - 60) return diag::fail("E3200", "bad archive member size");
            const std::string_view name = hdr.substr(0, 16);
            const std::string_view data = b.substr(p + 60, size);
            // "/" linker members and "//" long names are not objects.
            if (!name.starts_with("/ ") && !name.starts_with("// ")) scanObject(data, info, sawCode);
            p += 60 + size + (size & 1);
        }
    } else if (b.size() >= 20) {
        scanObject(b, info, sawCode);
    } else {
        return diag::fail("E3200", "not a COFF archive or object");
    }
    info.importOnly = !sawCode;
    std::ranges::sort(info.runtimes);
    std::ranges::sort(info.iteratorDebugLevels);
    std::ranges::sort(info.machines);
    return info;
}

namespace {
std::string joinStrings(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : ",") + x;
    return s.empty() ? "-" : s;
}
std::vector<std::string> splitComma(std::string_view s) {
    std::vector<std::string> out;
    if (s == "-") return out;
    std::size_t start = 0;
    while (start <= s.size()) {
        auto end = s.find(',', start);
        if (end == std::string_view::npos) end = s.size();
        if (end > start) out.emplace_back(s.substr(start, end - start));
        start = end + 1;
    }
    return out;
}
}  // namespace

diag::Result<LibInfo> libInfo(const std::filesystem::path& lib, const std::filesystem::path& cacheFile) {
    static std::mutex mu;
    const std::lock_guard lock(mu);
    const auto st = platform::statFile(lib);
    if (!st.exists) return diag::fail("E3200", std::format("library '{}' does not exist", platform::toUtf8(lib)));
    const std::string key = std::format("{}\t{}\t{}", platform::toUtf8(lib), st.size, st.mtimeNs);
    std::map<std::string, std::string> cache;  // key -> value
    if (auto text = platform::readFile(cacheFile)) {
        std::istringstream in(*text);
        std::string line;
        while (std::getline(in, line)) {
            // path \t size \t mtime \t value
            std::size_t tabs = 0, i = 0;
            for (; i < line.size() && tabs < 3; ++i)
                if (line[i] == '\t') ++tabs;
            if (tabs == 3) cache[line.substr(0, i - 1)] = line.substr(i);
        }
    }
    if (auto it = cache.find(key); it != cache.end()) {
        // runtimes \t idls \t machines \t flags
        std::vector<std::string> f;
        std::istringstream in(it->second);
        std::string part;
        while (std::getline(in, part, '\t')) f.push_back(part);
        if (f.size() == 4) {
            LibInfo info;
            info.runtimes = splitComma(f[0]);
            info.iteratorDebugLevels = splitComma(f[1]);
            for (const auto& m : splitComma(f[2])) {
                unsigned v = 0;
                std::from_chars(m.data(), m.data() + m.size(), v, 16);
                info.machines.push_back(static_cast<std::uint16_t>(v));
            }
            info.ltcg = f[3].find('L') != std::string::npos;
            info.importOnly = f[3].find('I') != std::string::npos;
            return info;
        }
    }
    auto bytes = platform::readFile(lib);
    if (!bytes) return std::unexpected(bytes.error());
    auto info = readLibInfo(*bytes);
    if (!info) {
        auto e = info.error();
        e.withNote(std::format("while reading {}", platform::toUtf8(lib)));
        return std::unexpected(std::move(e));
    }
    std::vector<std::string> machines;
    for (auto m : info->machines) machines.push_back(std::format("{:x}", m));
    std::string flags = std::string(info->ltcg ? "L" : "") + (info->importOnly ? "I" : "");
    cache[key] = std::format("{}\t{}\t{}\t{}", joinStrings(info->runtimes), joinStrings(info->iteratorDebugLevels),
                             joinStrings(machines), flags.empty() ? "-" : flags);
    // Drop entries for older versions of the same file.
    const std::string prefix = platform::toUtf8(lib) + "\t";
    std::string out;
    for (const auto& [k, v] : cache)
        if (!k.starts_with(prefix) || k == key) out += k + "\t" + v + "\n";
    (void)platform::atomicWrite(cacheFile, out);
    return info;
}

std::string_view runtimeLibraryName(bool staticCrt, bool debug) noexcept {
    if (staticCrt) return debug ? "MTd_StaticDebug" : "MT_StaticRelease";
    return debug ? "MDd_DynamicDebug" : "MD_DynamicRelease";
}

std::uint16_t machineFor(std::string_view arch) noexcept {
    if (arch == "x64") return 0x8664;
    if (arch == "arm64") return 0xAA64;
    if (arch == "x86") return 0x14C;
    return 0;
}

}  // namespace cmakeplus::pkg
