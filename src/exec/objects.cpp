#include <windhover/exec/objects.hpp>

#include <windhover/fp/path.hpp>

#include <algorithm>
#include <format>
#include <vector>

namespace windhover::exec {

namespace {

constexpr std::uint32_t kLfPrecomp = 0x1509, kLfEndPrecomp = 0x0014, kSObjName = 0x1101;
constexpr std::uint32_t kSymbols = 0xF1, kStrings = 0xF3, kChecksums = 0xF4, kIgnore = 0x80000000;

// Little-endian integer of `n` bytes at `off`; 0 outside the file.
std::uint32_t rd(std::string_view d, std::size_t off, std::size_t n) {
    if (off > d.size() || n > d.size() - off) return 0;
    std::uint32_t v = 0;
    for (std::size_t i = n; i-- > 0;) v = (v << 8) | static_cast<unsigned char>(d[off + i]);
    return v;
}

void wr(std::string& d, std::size_t off, std::uint32_t v) {
    if (off > d.size() || 4 > d.size() - off) return;
    for (std::size_t i = 0; i < 4; ++i) d[off + i] = static_cast<char>((v >> (8 * i)) & 0xFF);
}

void pad(std::string& s) { s.resize((s.size() + 3) & ~std::size_t{3}); }

struct Section {
    std::size_t header = 0;  // offset of its header
    std::string_view name;
    std::size_t at = 0, size = 0;  // its data
};

struct Coff {
    bool big = false;
    std::vector<Section> sections;  // empty: no object
};

Coff readCoff(std::string_view d) {
    Coff c;
    c.big = rd(d, 0, 2) == 0 && rd(d, 2, 2) == 0xFFFF && d.size() >= 56;
    if (!c.big && rd(d, 0, 2) != 0x8664 && rd(d, 0, 2) != 0xAA64 && rd(d, 0, 2) != 0x14C) return c;
    const std::size_t count = c.big ? rd(d, 44, 4) : rd(d, 2, 2);
    const std::size_t table = c.big ? 56 : 20 + rd(d, 16, 2);
    if (table > d.size() || count > (d.size() - table) / 40) return c;
    for (std::size_t i = 0; i < count; ++i) {
        Section s;
        s.header = table + 40 * i;
        s.name = d.substr(s.header, 8);
        s.name = s.name.substr(0, s.name.find('\0'));
        s.size = rd(d, s.header + 16, 4);
        s.at = rd(d, s.header + 20, 4);
        if (s.at == 0) s.size = 0;  // .bss
        if (s.at > d.size() || s.size > d.size() - s.at) return {};
        c.sections.push_back(s);
    }
    return c;
}

struct Part {  // of a .debug$S section
    std::uint32_t kind = 0;
    std::size_t at = 0, size = 0;  // its content, in the section
};

std::vector<Part> parts(std::string_view s) {
    std::vector<Part> out;
    if (rd(s, 0, 4) != 4) return out;  // CV_SIGNATURE_C13
    for (std::size_t p = 4; p + 8 <= s.size();) {
        const std::size_t size = rd(s, p + 4, 4);
        if (size > s.size() - p - 8) return {};
        out.push_back({rd(s, p, 4), p + 8, size});
        p += 8 + ((size + 3) & ~std::size_t{3});
    }
    return out;
}

// Where the section's relocations are: 10 bytes each, the first 4 the place.
std::pair<std::size_t, std::size_t> relocations(std::string_view d, const Section& s) {
    const std::size_t at = rd(d, s.header + 24, 4);
    std::size_t n = rd(d, s.header + 32, 2);
    if (n == 0xFFFF) n = rd(d, at, 4);  // the first one holds the number
    return at > d.size() || n > (d.size() - at) / 10 ? std::pair{d.size(), std::size_t{0}} : std::pair{at, n};
}

// New data for a section goes to the end of the file, so that nothing else moves.
void replaceSection(std::string& d, const Section& s, std::string_view data) {
    pad(d);
    wr(d, s.header + 16, static_cast<std::uint32_t>(data.size()));
    wr(d, s.header + 20, static_cast<std::uint32_t>(d.size()));
    d += data;
}

bool isAbsolute(std::string_view name) { return name.starts_with("\\\\") || (name.size() > 1 && name[1] == ':'); }

// The section with the object's file names, which are all in one.
std::optional<std::string> absoluteNames(std::string_view s, std::string_view root) {
    const auto all = parts(s);
    const auto strings = std::ranges::find(all, kStrings, &Part::kind), files = std::ranges::find(all, kChecksums, &Part::kind);
    if (strings == all.end() || files == all.end()) return std::nullopt;
    std::string table(s.substr(strings->at, strings->size)), out(s);
    bool changed = false;
    for (std::size_t p = files->at; p + 6 <= files->at + files->size; p += (6 + std::size_t{rd(s, p + 4, 1)} + 3) & ~std::size_t{3}) {
        const std::size_t at = rd(s, p, 4);
        if (at >= strings->size) return std::nullopt;
        const std::string name = table.substr(at, table.find('\0', at) - at);
        if (name.empty() || isAbsolute(name)) continue;
        wr(out, p, static_cast<std::uint32_t>(table.size()));
        table += root;
        table += '\\';
        table += name;
        table += '\0';
        changed = true;
    }
    if (!changed) return std::nullopt;
    wr(out, strings->at - 8, kIgnore | kStrings);
    pad(out);
    const std::size_t head = out.size();
    out.resize(head + 8);
    wr(out, head, kStrings);
    wr(out, head + 4, static_cast<std::uint32_t>(table.size()));
    out += table;
    pad(out);
    return out;
}

// The object's own name: the linker looks for a precompiled header's object in
// a library by it. `moved` gets the end of the old name and by how much what
// follows it moves.
std::optional<std::string> withOwnName(std::string_view s, std::string_view name, std::pair<std::size_t, std::uint32_t>& moved) {
    for (const auto& p : parts(s)) {
        const std::size_t size = rd(s, p.at, 2), end = p.at + 2 + size;
        if (p.kind != kSymbols || rd(s, p.at + 2, 2) != kSObjName) continue;
        if (size < 7 || 2 + size > p.size || name.size() > 0xFF00) return std::nullopt;
        std::string_view old = s.substr(p.at + 8, size - 6);
        old = old.substr(0, old.find('\0'));
        if (old == name) return std::nullopt;
        std::string record(s.substr(p.at + 2, 6));
        record += name;
        record += '\0';
        while ((record.size() + 2) % 4 != (size + 2) % 4) record += '\0';  // the rest keeps its alignment
        std::string out(s.substr(0, p.at));
        out += static_cast<char>(record.size() & 0xFF);
        out += static_cast<char>(record.size() >> 8);
        out += record;
        const auto by = static_cast<std::uint32_t>(record.size() - size);  // may wrap around
        wr(out, p.at - 4, static_cast<std::uint32_t>(p.size) + by);
        out += s.substr(end);
        moved = {end, by};
        return out;
    }
    return std::nullopt;
}

// The types of an object made with a precompiled header begin with a record
// that names the header's object: size, kind, first type, count, signature, name.
std::optional<std::string> withPchIn(std::string_view s, std::string_view dir) {
    const std::size_t size = rd(s, 4, 2);
    if (rd(s, 6, 2) != kLfPrecomp || size < 14 || size + 6 > s.size()) return std::nullopt;
    std::string_view old = s.substr(20, size - 14);
    old = old.substr(0, old.find('\0'));
    const std::string name = std::string(dir) + "\\" + std::string(old.substr(old.find_last_of("\\/") + 1));
    if (fp::asciiLower(name) == fp::asciiLower(old)) return std::nullopt;
    std::string record(s.substr(6, 14));
    record += name;
    record += '\0';
    while ((record.size() + 2) % 4 != 0) record += static_cast<char>(0xF0 | (4 - (record.size() + 2) % 4));  // LF_PAD
    std::string out(s.substr(0, 4));
    out += static_cast<char>(record.size() & 0xFF);
    out += static_cast<char>(record.size() >> 8);
    out += record;
    out += s.substr(6 + size);
    return out;
}

std::string backslashes(std::string_view path) {
    std::string out(path);
    std::ranges::replace(out, '/', '\\');
    while (out.ends_with('\\')) out.pop_back();
    return out;
}

struct Symbol {
    std::string_view name, rest;  // rest: value, section, type, storage class
    bool operator==(const Symbol&) const = default;
};

std::vector<Symbol> symbols(std::string_view d, bool big) {
    const std::size_t table = rd(d, big ? 48 : 8, 4), count = rd(d, big ? 52 : 12, 4), size = big ? 20 : 18;
    std::vector<Symbol> out;
    if (table > d.size() || count > (d.size() - table) / size) return out;
    const std::string_view strings = d.substr(table + count * size);
    for (std::size_t i = 0; i < count; ++i) {
        const std::string_view s = d.substr(table + i * size, size);
        std::string_view name = s.substr(0, 8);
        if (rd(s, 0, 4) == 0) name = strings.substr(std::min<std::size_t>(rd(s, 4, 4), strings.size()));
        out.push_back({name.substr(0, name.find('\0')), s.substr(8, size - 9)});
        i += rd(s, size - 1, 1);  // auxiliary records: sizes and checksums of sections
    }
    return out;
}

}  // namespace

std::optional<std::string> localObject(std::string_view object, std::string_view root, std::string_view path, std::string_view pchDir) {
    const Coff c = readCoff(object);
    const std::string base = backslashes(root), self = base + "\\" + backslashes(path), pch = backslashes(pchDir);
    std::optional<std::string> out;
    const auto replace = [&](const Section& s, const std::optional<std::string>& data) {
        if (!data) return;
        if (!out) out.emplace(object);
        replaceSection(*out, s, *data);
    };
    for (const auto& s : c.sections) {
        const std::string_view data = object.substr(s.at, s.size);
        if (s.name == ".debug$S") {
            std::pair<std::size_t, std::uint32_t> moved;
            const auto named = withOwnName(data, self, moved);
            const auto files = absoluteNames(named ? *named : data, base);
            replace(s, files ? files : named);
            if (!named) continue;
            const auto [at, n] = relocations(object, s);
            for (std::size_t p = at; p < at + n * 10; p += 10)
                if (const auto place = rd(object, p, 4); place >= moved.first && (p > at || rd(object, s.header + 32, 2) != 0xFFFF))
                    wr(*out, p, place + moved.second);
        } else if (s.name == ".debug$T" && !pch.empty()) replace(s, withPchIn(data, pch));
    }
    return out;
}

void signObject(std::string& d, std::uint32_t signature) {
    std::vector<std::size_t> at;
    for (const auto& s : readCoff(d).sections) {
        const std::string_view data = std::string_view(d).substr(s.at, s.size);
        if (s.name == ".debug$P" || s.name == ".debug$T") {
            for (std::size_t p = 4; p + 4 <= data.size(); p += 2 + std::size_t{rd(data, p, 2)}) {
                const auto kind = rd(data, p + 2, 2);
                if (kind == kLfPrecomp) at.push_back(s.at + p + 12);
                if (kind == kLfEndPrecomp) at.push_back(s.at + p + 4);
                if (kind == kLfPrecomp || kind == kLfEndPrecomp || s.name == ".debug$T") break;
            }
        } else if (s.name == ".debug$S") {
            for (const auto& p : parts(data))
                if (p.kind == kSymbols && rd(data, p.at + 2, 2) == kSObjName && rd(data, p.at + 4, 4) != 0) at.push_back(s.at + p.at + 4);
        }
    }
    for (const auto p : at) wr(d, p, signature);
    // The symbol that makes the linker take the header's object out of a
    // library is named after that object's path. In users it stands in .drectve.
    constexpr std::string_view kSymbol = "__@@_PchSym_@";
    const std::string name = std::format("{}kestrel@{:08x}", kSymbol, signature);
    for (std::size_t p = d.find(kSymbol); p != std::string::npos; p = d.find(kSymbol, p + name.size())) {
        const std::size_t end = d.find_first_of(std::string_view(" \"\0", 3), p);
        if (end == std::string::npos || end - p < name.size()) return;
        const std::size_t less = end - p - name.size();
        const auto all = readCoff(d).sections;
        const auto in = std::ranges::find_if(all, [&](const Section& s) { return s.name == ".drectve" && s.at <= p && p < s.at + s.size; });
        if (in == all.end()) {
            d.replace(p, end - p, name + std::string(less, d[end] == '\0' ? '\0' : ' '));
        } else if (less > 0) {  // shorter, so that the old name's length does not show
            const std::size_t after = in->at + in->size;
            d.replace(p, after - p, name + d.substr(end, after - end) + std::string(less, ' '));
            wr(d, in->header + 16, static_cast<std::uint32_t>(in->size - less));
        } else {
            d.replace(p, end - p, name);
        }
    }
}

bool sameCode(std::string_view a, std::string_view b) {
    const Coff ca = readCoff(a), cb = readCoff(b);
    if (ca.sections.empty() || ca.big != cb.big || ca.sections.size() != cb.sections.size()) return false;
    for (std::size_t i = 0; i < ca.sections.size(); ++i) {
        const Section &x = ca.sections[i], &y = cb.sections[i];
        if (x.name != y.name) return false;
        if (x.name.starts_with(".debug$") || x.name == ".chks64") continue;
        const auto relocated = [](std::string_view d, const Section& s) {
            const auto [at, n] = relocations(d, s);
            return d.substr(at, n * 10);
        };
        if (a.substr(x.at, x.size) != b.substr(y.at, y.size) || rd(a, x.header + 16, 4) != rd(b, y.header + 16, 4) ||
            rd(a, x.header + 36, 4) != rd(b, y.header + 36, 4) || relocated(a, x) != relocated(b, y))
            return false;
    }
    return symbols(a, ca.big) == symbols(b, cb.big);
}

}  // namespace windhover::exec
