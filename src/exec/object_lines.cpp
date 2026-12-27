#include <cmakeplus/exec/object_lines.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <source_location>
#include <string_view>
#include <unordered_map>

namespace cmakeplus::exec {

namespace {

// Thrown inside this file for everything that is not understood, and for lines that are gone.
struct Unknown {
    std::source_location at = std::source_location::current();
};

template <class T>
T load(std::string_view d, std::size_t at) {
    if (at > d.size() || d.size() - at < sizeof(T)) throw Unknown{};
    T v;
    std::memcpy(&v, d.data() + at, sizeof v);
    return v;
}
template <class T>
void store(std::string& d, std::size_t at, T v) {
    if (at > d.size() || d.size() - at < sizeof(T)) throw Unknown{};
    std::memcpy(d.data() + at, &v, sizeof v);
}

struct Cursor {
    std::string_view d;
    std::size_t at = 0;

    template <class T>
    T get() {
        const T v = load<T>(d, at);
        at += sizeof(T);
        return v;
    }
    void skip(std::uint64_t n) {
        if (n > d.size() - at) throw Unknown{};
        at += static_cast<std::size_t>(n);
    }
    std::uint64_t uleb() {
        std::uint64_t v = 0;
        for (unsigned shift = 0;; shift += 7) {
            const auto b = get<std::uint8_t>();
            if (shift < 64) v |= std::uint64_t{b & 0x7fU} << shift;
            if (!(b & 0x80)) return v;
        }
    }
    std::int64_t sleb() {
        std::int64_t v = 0;
        for (unsigned shift = 0;;) {
            const auto b = get<std::uint8_t>();
            if (shift < 64) v |= static_cast<std::int64_t>(std::uint64_t{b & 0x7fU} << shift);
            shift += 7;
            if (b & 0x80) continue;
            if (shift < 64 && (b & 0x40)) v |= static_cast<std::int64_t>(~std::uint64_t{0} << shift);
            return v;
        }
    }
    std::string_view string() {
        const auto end = d.find('\0', at);
        if (end == std::string_view::npos) throw Unknown{};
        const auto s = d.substr(at, end - at);
        at = end + 1;
        return s;
    }
};

std::string ulebBytes(std::uint64_t v) {
    std::string out;
    do {
        out += static_cast<char>(static_cast<unsigned char>((v & 0x7f) | (v > 0x7f ? 0x80 : 0)));
        v >>= 7;
    } while (v);
    return out;
}
std::string slebBytes(std::int64_t v) {
    std::string out;
    while (true) {
        const auto b = static_cast<std::uint8_t>(v & 0x7f);
        v >>= 7;
        if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) {
            out += static_cast<char>(b);
            return out;
        }
        out += static_cast<char>(b | 0x80);
    }
}

// A positive number in exactly n bytes, padded; signed ones need the sign bit clear.
void storeLeb(std::string& d, std::size_t at, std::size_t n, std::uint64_t v, bool isSigned) {
    for (std::size_t i = 0; i < n; ++i, v >>= 7) d[at + i] = static_cast<char>((v & 0x7f) | (i + 1 < n ? 0x80U : 0U));
    if (v != 0 || (isSigned && (static_cast<unsigned char>(d[at + n - 1]) & 0x40))) throw Unknown{};
}

struct Section {
    std::string_view name;
    std::uint32_t type = 0, link = 0, info = 0;
    std::uint64_t flags = 0, offset = 0, size = 0, align = 0, entry = 0;
};

struct Elf {
    std::string bytes;
    std::vector<Section> sections;
    std::size_t table = 0;  // of section headers

    explicit Elf(std::string b) : bytes(std::move(b)) {
        const std::string_view d = bytes;
        // 64 bit, little endian, relocatable.
        if (!d.starts_with("\x7f" "ELF\x02\x01") || load<std::uint16_t>(d, 16) != 1) throw Unknown{};
        table = load<std::uint64_t>(d, 40);
        std::uint64_t count = load<std::uint16_t>(d, 60);
        std::uint32_t names = load<std::uint16_t>(d, 62);
        if (load<std::uint16_t>(d, 58) != 64) throw Unknown{};
        if (count == 0) count = load<std::uint64_t>(d, table + 32);
        if (names == 0xffff) names = load<std::uint32_t>(d, table + 40);
        if (count > d.size() / 64) throw Unknown{};
        sections.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto& s = sections[i];
            const std::size_t h = table + i * 64;
            s.type = load<std::uint32_t>(d, h + 4);
            s.flags = load<std::uint64_t>(d, h + 8);
            s.offset = load<std::uint64_t>(d, h + 24);
            s.size = load<std::uint64_t>(d, h + 32);
            s.link = load<std::uint32_t>(d, h + 40);
            s.info = load<std::uint32_t>(d, h + 44);
            s.align = load<std::uint64_t>(d, h + 48);
            s.entry = load<std::uint64_t>(d, h + 56);
            if (s.type != 8 && (s.offset > d.size() || s.size > d.size() - s.offset)) throw Unknown{};
        }
        const auto strings = data(names);
        for (std::size_t i = 0; i < count; ++i) {
            Cursor c{strings, load<std::uint32_t>(d, table + i * 64)};
            sections[i].name = c.string();
        }
    }
    [[nodiscard]] std::string_view data(std::size_t i) const {
        if (i >= sections.size() || sections[i].type == 8) throw Unknown{};
        return std::string_view(bytes).substr(sections[i].offset, sections[i].size);
    }
    // 0: there is none. Two of them (one per function, or in groups) are not understood.
    [[nodiscard]] std::size_t find(std::string_view name) const {
        std::size_t found = 0;
        for (std::size_t i = 1; i < sections.size(); ++i)
            if (sections[i].name == name) {
                if (found || (sections[i].flags & 0x800)) throw Unknown{};  // SHF_COMPRESSED
                found = i;
            }
        return found;
    }
    [[nodiscard]] std::size_t relocations(std::size_t of) const {
        for (std::size_t i = 1; i < sections.size(); ++i)
            if (sections[i].type == 4 && sections[i].info == of) return i;
        return 0;
    }
};

// What the relocations of a debug section put at its offsets: positions in other debug sections.
std::unordered_map<std::uint64_t, std::uint64_t> targets(const Elf& e, std::size_t section, std::uint64_t below) {
    std::unordered_map<std::uint64_t, std::uint64_t> out;
    const auto r = e.relocations(section);
    if (!r) return out;
    const auto d = e.data(r), symbols = e.data(e.sections[r].link);
    for (std::size_t at = 0; at + 24 <= d.size(); at += 24) {
        const auto offset = load<std::uint64_t>(d, at);
        if (offset >= below) continue;
        const auto symbol = load<std::uint32_t>(d, at + 12);
        out[offset] = load<std::uint64_t>(symbols, std::size_t{symbol} * 24 + 8) + load<std::uint64_t>(d, at + 16);
    }
    return out;
}

using FileMap = std::vector<const LineMove*>;  // by file number

struct LineUnit {
    std::size_t start = 0, program = 0, end = 0;
    std::uint8_t minimum = 1, base = 0, range = 1, opcodes = 0;
    std::vector<std::uint8_t> lengths;
    int version = 0;
    FileMap files;
};

std::string joined(std::string_view dir, std::string_view name) {
    if (name.starts_with('/') || dir.empty()) return std::string(name);
    std::string s(dir);
    if (!s.ends_with('/')) s += '/';
    s += name;
    return s;
}
std::string normal(const std::string& p) { return platform::toUtf8(platform::fromUtf8(p).lexically_normal()); }

// The header of the line table that starts at `at`.
LineUnit lineUnit(const Elf& e, std::size_t section, std::size_t at, const std::string& directory, const std::vector<LineMove>& moves) {
    const auto d = e.data(section);
    LineUnit u;
    u.start = at;
    Cursor c{d, at};
    const auto length = c.get<std::uint32_t>();
    if (length >= 0xfffffff0) throw Unknown{};
    u.end = c.at + length;
    if (u.end > d.size()) throw Unknown{};
    c.d = d.substr(0, u.end);
    u.version = c.get<std::uint16_t>();
    if (u.version < 4 || u.version > 5) throw Unknown{};
    if (u.version == 5 && (c.get<std::uint8_t>() != 8 || c.get<std::uint8_t>() != 0)) throw Unknown{};
    const auto header = c.get<std::uint32_t>();
    u.program = c.at + header;
    if (u.program > u.end) throw Unknown{};
    u.minimum = c.get<std::uint8_t>();
    if (c.get<std::uint8_t>() != 1) throw Unknown{};  // VLIW
    c.skip(1);
    u.base = c.get<std::uint8_t>();
    u.range = c.get<std::uint8_t>();
    u.opcodes = c.get<std::uint8_t>();
    if (u.range == 0 || u.opcodes < 10) throw Unknown{};
    for (int i = 1; i < u.opcodes; ++i) u.lengths.push_back(c.get<std::uint8_t>());

    std::vector<std::string> dirs;
    const auto file = [&](std::string_view name, std::uint64_t dir) {
        const std::string base = dir < dirs.size() ? dirs[dir] : throw Unknown{};
        const auto path = normal(joined(joined(directory, base), name));
        const LineMove* move = nullptr;
        for (const auto& m : moves)
            if (m.path == path) move = &m;
        u.files.push_back(move);
    };
    if (u.version == 4) {
        dirs.push_back(directory);
        while (true) {
            const auto s = c.string();
            if (s.empty()) break;
            dirs.emplace_back(joined(directory, s));
        }
        u.files.push_back(nullptr);
        while (true) {
            const auto s = c.string();
            if (s.empty()) break;
            const auto dir = c.uleb();
            c.uleb();
            c.uleb();
            file(s, dir);
        }
        return u;
    }
    const auto places = targets(e, section, u.program);
    const auto strings = e.find(".debug_line_str"), plainStrings = e.find(".debug_str");
    const auto table = [&](auto&& entry) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> format(c.get<std::uint8_t>());
        for (auto& f : format) f = {c.uleb(), c.uleb()};
        for (auto count = c.uleb(); count-- > 0;) {
            std::string_view name;
            std::uint64_t dir = 0;
            for (const auto& [content, form] : format) {
                std::uint64_t value = 0;
                switch (form) {
                    case 0x08: {  // string
                        const auto s = c.string();
                        if (content == 1) name = s;
                        break;
                    }
                    case 0x1f:    // line_strp
                    case 0x0e: {  // strp
                        const auto it = places.find(c.at);
                        const auto offset = c.get<std::uint32_t>();
                        const auto from = form == 0x1f ? strings : plainStrings;
                        if (content != 1) break;
                        if (!from) throw Unknown{};
                        Cursor s{e.data(from), static_cast<std::size_t>(it == places.end() ? offset : it->second)};
                        name = s.string();
                        break;
                    }
                    case 0x0f: value = c.uleb(); break;                  // udata
                    case 0x0b: value = c.get<std::uint8_t>(); break;    // data1
                    case 0x05: value = c.get<std::uint16_t>(); break;   // data2
                    case 0x1e: c.skip(16); break;                        // data16
                    default: throw Unknown{};
                }
                if (content == 2) dir = value;
            }
            entry(name, dir);
        }
    };
    table([&](std::string_view name, std::uint64_t) { dirs.emplace_back(dirs.empty() ? joined(directory, name) : joined(dirs[0], name)); });
    table(file);
    return u;
}

std::uint32_t moved(const LineMove* m, std::uint64_t line) {
    if (!m || line == 0) return static_cast<std::uint32_t>(line);
    if (line >= m->lines->size() || (*m->lines)[line] == 0) throw Unknown{};
    return (*m->lines)[line];
}

// The line program with every row on its new line, encoded as LLVM and GNU as
// do it, so that the object equals a compiled one. `places`: the operands of
// DW_LNE_set_address, old and new position.
std::string moveProgram(std::string_view d, const LineUnit& u, bool& changed, std::vector<std::pair<std::size_t, std::size_t>>& places) {
    std::string out(d.substr(u.start, u.program - u.start));
    Cursor c{d.substr(0, u.end), u.program};
    std::uint64_t file = 1;
    std::int64_t line = 1, last = 1, written = 1;  // the line now, and in the row before: its old and its new one
    // The advances right before a row belong to it.
    constexpr std::size_t kNone = std::string_view::npos;
    std::size_t run = kNone;     // where they start in the input
    std::uint64_t advance = 0;   // of the address
    const std::uint64_t most = (255U - u.opcodes) / u.range;
    const auto row = [&] {
        const std::int64_t target = file < u.files.size() ? moved(u.files[file], static_cast<std::uint64_t>(line)) : line;
        changed |= target != line;
        std::int64_t by = target - written;
        if (by == line - last) {
            out += c.d.substr(run, c.at - run);
        } else {
            auto biased = static_cast<std::uint64_t>(by - static_cast<std::int8_t>(u.base));
            const bool far = biased >= u.range || biased + u.opcodes > 255;
            if (far) {
                out += '\x03';
                out += slebBytes(by);
                by = 0;
                biased = static_cast<std::uint64_t>(-static_cast<std::int64_t>(static_cast<std::int8_t>(u.base)));
            }
            biased += u.opcodes;
            const auto byte = [&](std::uint64_t v) { out += static_cast<char>(static_cast<unsigned char>(v)); };
            if (by == 0 && advance == 0) {
                byte(1);
            } else if (biased + advance * u.range <= 255) {
                byte(biased + advance * u.range);
            } else if (advance >= most && biased + (advance - most) * u.range <= 255) {
                byte(8);
                byte(biased + (advance - most) * u.range);
            } else {
                byte(2);
                out += ulebBytes(advance);
                byte(far ? 1 : biased);
            }
        }
        last = line;
        written = target;
        run = kNone;
        advance = 0;
    };
    while (c.at < u.end) {
        const std::size_t from = c.at;
        const auto op = c.get<std::uint8_t>();
        const bool belongs = op >= u.opcodes || op == 1 || op == 2 || op == 3 || op == 8;
        if (belongs && run == kNone) run = from;
        if (op >= u.opcodes) {
            line += static_cast<std::int8_t>(u.base) + (op - u.opcodes) % u.range;
            advance += (op - u.opcodes) / u.range;
            row();
        } else if (op == 1) {
            row();
        } else if (op == 2) {
            advance += c.uleb();
        } else if (op == 3) {
            line += c.sleb();
        } else if (op == 8) {
            advance += most;
        } else {
            std::size_t place = 0;
            bool end = false;
            if (op == 0) {
                const auto length = c.uleb();
                const std::size_t body = c.at;
                const auto what = c.get<std::uint8_t>();
                c.at = body;
                c.skip(length);
                if (what == 2) place = body + 1;
                if (what == 3) throw Unknown{};  // DW_LNE_define_file
                end = what == 1;
            } else if (op == 4) {
                file = c.uleb();
            } else if (op == 9) {
                c.skip(2);
            } else {
                for (int i = 0; i < u.lengths[op - 1U]; ++i) c.uleb();
            }
            // Only the address advances before the end of a sequence, or between other things.
            const std::size_t first = run == kNone ? from : run;
            if (line != last) throw Unknown{};
            if (place) places.emplace_back(place, out.size() + (place - first));
            out += c.d.substr(first, c.at - first);
            run = kNone;
            advance = 0;
            if (end) {
                file = 1;
                line = last = written = 1;
            }
        }
    }
    return out;
}

struct Attribute {
    std::uint64_t name = 0, form = 0;
    std::int64_t constant = 0;
    std::size_t at = 0, length = 0;  // of an implicit constant, in the abbreviations
    std::size_t start = 0, end = 0;  // of all of it, there
};
struct Abbreviation {
    std::vector<Attribute> attributes;
    std::size_t at = 0, end = 0;  // what follows its code
};
struct Abbreviations {
    std::unordered_map<std::uint64_t, Abbreviation> byCode;
    std::uint64_t last = 0;  // the highest code
    std::size_t end = 0;     // where the 0 after the last one is
};

Abbreviations abbreviations(std::string_view d, std::size_t at) {
    Abbreviations out;
    Cursor c{d, at};
    while (true) {
        out.end = c.at;
        const auto code = c.uleb();
        if (code == 0) return out;
        out.last = std::max(out.last, code);
        auto& a = out.byCode[code];
        a.at = c.at;
        c.uleb();
        c.skip(1);
        while (true) {
            Attribute x;
            x.start = c.at;
            x.name = c.uleb();
            x.form = c.uleb();
            if (x.form == 0x21) {
                x.at = c.at;
                x.constant = c.sleb();
                x.length = c.at - x.at;
            }
            x.end = c.at;
            if (!x.name && !x.form) break;
            a.attributes.push_back(x);
        }
        a.end = c.at;
    }
}

// Puts `now` in the place of a section; what follows moves along.
void replaceSection(Elf& e, std::size_t section, const std::string& now) {
    const auto& s = e.sections[section];
    const std::size_t from = s.offset, to = from + s.size;
    // By a multiple of every alignment, so that the rest stays aligned.
    std::uint64_t align = 16;
    for (const auto& o : e.sections) align = std::max(align, o.align);
    if (align > 4096 || !std::has_single_bit(align)) throw Unknown{};
    std::uint64_t grow = now.size() > s.size ? (now.size() - s.size + align - 1) / align * align : 0;
    std::string out = e.bytes.substr(0, from) + now;
    out.append(to + grow - out.size(), '\0');
    out.append(e.bytes, to, std::string::npos);
    std::size_t table = e.table;
    if (table >= to) {
        table += grow;
        store<std::uint64_t>(out, 40, table);
    } else if (table > from) {
        throw Unknown{};
    }
    for (std::size_t i = 0; i < e.sections.size(); ++i) {
        if (i == section) store<std::uint64_t>(out, table + i * 64 + 32, now.size());
        else if (e.sections[i].offset >= to) store<std::uint64_t>(out, table + i * 64 + 24, e.sections[i].offset + grow);
        else if (e.sections[i].type != 8 && e.sections[i].size && e.sections[i].offset + e.sections[i].size > from) throw Unknown{};
    }
    e = Elf(std::move(out));
}

// Reads an attribute: its value and size, where that is a plain number.
std::pair<std::uint64_t, std::size_t> value(Cursor& c, const Attribute& x) {
    std::uint64_t v = 0;
    std::size_t size = 0;
    switch (x.form) {
        case 0x0b: case 0x11: case 0x0c: case 0x25: case 0x29: v = c.get<std::uint8_t>(); size = 1; break;
        case 0x05: case 0x12: case 0x26: case 0x2a: v = c.get<std::uint16_t>(); size = 2; break;
        case 0x27: case 0x2b: c.skip(3); break;
        case 0x06: case 0x13: case 0x17: case 0x0e: case 0x1f: case 0x28: case 0x2c: case 0x10: v = c.get<std::uint32_t>(); size = 4; break;
        case 0x07: case 0x14: case 0x20: case 0x01: c.skip(8); break;
        case 0x1e: c.skip(16); break;
        case 0x0d: c.sleb(); break;
        case 0x0f: case 0x15: case 0x1a: case 0x1b: case 0x22: case 0x23: case 0x1f01: case 0x1f02: v = c.uleb(); break;
        case 0x08: c.string(); break;
        case 0x0a: c.skip(c.get<std::uint8_t>()); break;
        case 0x03: c.skip(c.get<std::uint16_t>()); break;
        case 0x04: c.skip(c.get<std::uint32_t>()); break;
        case 0x09: case 0x18: c.skip(c.uleb()); break;
        case 0x19: break;
        case 0x21: v = static_cast<std::uint64_t>(x.constant); break;
        default: throw Unknown{};
    }
    return {v, size};
}

// An entry whose new line needs another size or, being part of the
// abbreviation that it shares, another value: gets an abbreviation of its own
// that holds some of its coordinates, so that the entry keeps its size.
struct Rewrite {
    const Abbreviation* abbreviation;
    std::map<std::size_t, std::uint64_t> lines;  // by attribute
};
void rewrite(Elf& e, std::size_t info, std::size_t abbrev, const std::map<std::size_t, Rewrite>& entries, std::uint64_t last) {
    const std::size_t infoAt = e.sections[info].offset;
    std::vector<std::uint64_t> relocated;
    if (const auto r = e.relocations(info))
        for (std::size_t at = e.sections[r].offset, end = at + e.sections[r].size; at + 24 <= end; at += 24) relocated.push_back(load<std::uint64_t>(e.bytes, at));
    std::ranges::sort(relocated);
    std::string more;
    std::map<std::string, std::uint64_t> codes;
    for (const auto& [at, x] : entries) {
        const auto& a = *x.abbreviation;
        const auto spelled = e.data(abbrev);
        struct Part {
            std::string bytes;  // in the entry
            std::uint64_t v = 0;
            bool coordinate = false;  // file, line or column, of the declaration or the call
        };
        std::vector<Part> parts;
        std::vector<std::size_t> coordinates;
        Cursor c{e.data(info), at};
        c.uleb();
        for (std::size_t k = 0; k < a.attributes.size(); ++k) {
            const auto name = a.attributes[k].name;
            const std::size_t start = c.at;
            Part p;
            p.v = value(c, a.attributes[k]).first;
            p.bytes = c.d.substr(start, c.at - start);
            p.coordinate = (name >= 0x39 && name <= 0x3b) || (name >= 0x57 && name <= 0x59);
            if (p.coordinate) coordinates.push_back(k);
            if (const auto line = x.lines.find(k); line != x.lines.end()) {
                p.v = line->second;
                if (p.v > 0xffff) throw Unknown{};
                p.bytes = {static_cast<char>(p.v & 0xff), static_cast<char>(p.v >> 8)};
            }
            parts.push_back(std::move(p));
        }
        const std::size_t size = c.at - at;
        const auto r = std::ranges::lower_bound(relocated, at);
        if ((r != relocated.end() && *r < at + size) || coordinates.size() > 6) throw Unknown{};
        // Which coordinates have to move into the abbreviation for the entry to keep its size.
        std::string code, shape, kept;
        bool fits = false;
        for (std::uint32_t inside = 0; !fits && inside < (1U << coordinates.size()); ++inside) {
            shape.clear();
            kept.clear();
            std::size_t from = a.at;
            for (std::size_t k = 0; k < parts.size(); ++k) {
                const auto n = std::ranges::find(coordinates, k) - coordinates.begin();
                const bool in = parts[k].coordinate && (inside >> n & 1U);
                if (!in) kept += parts[k].bytes;
                if (!in && !x.lines.contains(k)) continue;
                const auto& t = a.attributes[k];
                shape += spelled.substr(from, t.start - from);
                shape += ulebBytes(t.name) + (in ? '\x21' + slebBytes(static_cast<std::int64_t>(parts[k].v)) : std::string("\x05"));
                from = t.end;
            }
            shape += spelled.substr(from, a.end - from);
            const auto known = codes.find(shape);
            code = ulebBytes(known == codes.end() ? last + 1 : known->second);
            fits = code.size() + kept.size() == size;
        }
        if (!fits) throw Unknown{};
        if (codes.try_emplace(shape, last + 1).second) {
            ++last;
            more += code + shape;
        }
        e.bytes.replace(infoAt + at, size, code + kept);
    }
    std::string table(e.data(abbrev));
    replaceSection(e, abbrev, table.insert(table.size() - 1, more));
}

// Moves the DW_AT_decl_line and DW_AT_call_line of .debug_info[.dwo] in `e`.
bool moveDeclarations(Elf& e, bool dwo, const FileMap& files) {
    const auto info = e.find(dwo ? ".debug_info.dwo" : ".debug_info"), abbrev = e.find(dwo ? ".debug_abbrev.dwo" : ".debug_abbrev");
    if (!info) return false;
    if (!abbrev) throw Unknown{};
    const std::string_view d = e.data(info), ad = e.data(abbrev);
    const std::size_t infoAt = e.sections[info].offset, abbrevAt = e.sections[abbrev].offset;
    struct Edit {
        std::size_t at, size;  // in the file; size 0: leb128 of `length`
        std::size_t length;
        std::uint64_t value;
        bool isSigned;
    };
    std::vector<Edit> edits;
    std::map<std::size_t, Rewrite> rewrites;  // by entry
    std::uint64_t last = 0;
    std::vector<Abbreviations> tables;
    tables.reserve(64);  // rewrites point into them
    Cursor c{d, 0};
    while (c.at < d.size()) {
        const std::size_t start = c.at;
        const auto length = c.get<std::uint32_t>();
        if (length >= 0xfffffff0 || length > d.size() - c.at) throw Unknown{};
        const std::size_t end = c.at + length;
        const auto version = c.get<std::uint16_t>();
        std::size_t abbrevField = 0;
        std::uint8_t type = 1;
        if (version == 5) {
            type = c.get<std::uint8_t>();
            c.skip(1);
            abbrevField = c.at;
            c.skip(4);
            if (type == 4 || type == 5) c.skip(8);
            else if (type != 1 && type != 3) throw Unknown{};
        } else if (version == 4) {
            abbrevField = c.at;
            c.skip(5);
        } else {
            throw Unknown{};
        }
        if (type == 4) {  // a skeleton: everything is in the .dwo part
            c.at = end;
            continue;
        }
        std::uint64_t abbrevs = load<std::uint32_t>(d, abbrevField);
        if (const auto t = targets(e, info, abbrevField + 4); t.contains(abbrevField)) abbrevs = t.at(abbrevField);
        if (tables.size() == tables.capacity()) throw Unknown{};
        const auto& table = tables.emplace_back(abbreviations(ad, abbrevs));
        // A line that is part of the abbreviation is one for all its entries.
        // When they move to different ones, some get an abbreviation of their own.
        struct Shared {
            const Abbreviation* abbreviation;
            std::vector<std::int64_t> lines;  // per attribute, -1: something else
        };
        std::map<std::uint64_t, std::map<std::size_t, Shared>> shared;  // by code and entry

        struct Coordinates {
            std::size_t die;
            std::uint64_t file;
        };
        std::vector<Coordinates> known;  // sorted by die
        struct Pending {
            std::size_t die, origin;
            std::uint64_t line;
            Edit edit;
            std::int64_t* now;
            const Abbreviation* abbreviation;
            std::size_t index;
        };
        std::vector<Pending> pending;
        std::unordered_map<std::size_t, std::size_t> origins;
        const auto settle = [&](std::uint64_t file, std::uint64_t line, Edit edit, std::int64_t* now, std::size_t die, const Abbreviation* a, std::size_t index) {
            if (file >= files.size()) throw Unknown{};
            const std::uint64_t to = moved(files[file], line);
            if (now) {
                *now = static_cast<std::int64_t>(to);
                return;
            }
            if (to == line) return;
            if ((edit.size == 1 && to > 0xff) || (edit.size == 2 && to > 0xffff)) {
                const auto x = rewrites.try_emplace(start + die, Rewrite{a, {}}).first;
                x->second.lines[index] = to;
                return;
            }
            edit.value = to;
            edits.push_back(edit);
        };
        while (c.at < end) {
            const std::size_t die = c.at - start;
            const auto code = c.uleb();
            if (code == 0) continue;
            const auto it = table.byCode.find(code);
            if (it == table.byCode.end()) throw Unknown{};
            const auto& a = it->second;
            std::uint64_t file[2]{}, line[2]{};  // declared, called
            bool hasFile[2]{}, hasLine[2]{};
            Edit edit[2]{};
            std::size_t index[2]{}, origin = 0;
            for (std::size_t k = 0; k < a.attributes.size(); ++k) {
                const auto& x = a.attributes[k];
                const std::size_t at = c.at;
                const auto [v, size] = value(c, x);
                const int which = x.name == 0x58 || x.name == 0x59 ? 1 : 0;
                if (x.name == 0x3a || x.name == 0x58) {
                    file[which] = v;
                    hasFile[which] = true;
                } else if (x.name == 0x3b || x.name == 0x59) {
                    if (x.form != 0x21 && x.form != 0x0f && size == 0) throw Unknown{};
                    line[which] = v;
                    hasLine[which] = true;
                    index[which] = k;
                    edit[which] = {infoAt + at, size, c.at - at, 0, false};
                } else if (x.name == 0x31 || x.name == 0x47) {  // abstract origin, specification
                    if (x.form == 0x13 || x.form == 0x11 || x.form == 0x12 || x.form == 0x15) origin = v;
                    else if (x.form != 0x20) throw Unknown{};
                }
            }
            if (hasFile[0]) known.push_back({die, file[0]});
            else if (origin) origins.emplace(die, origin);
            for (int w = 0; w < 2; ++w) {
                if (!hasLine[w]) continue;
                std::int64_t* now = nullptr;
                if (a.attributes[index[w]].form == 0x21) {
                    auto& x = shared[code].try_emplace(start + die, Shared{&a, {}}).first->second;
                    x.lines.resize(a.attributes.size(), -1);
                    now = &x.lines[index[w]];
                }
                if (hasFile[w]) settle(file[w], line[w], edit[w], now, die, &a, index[w]);
                else if (w == 0 && origin) pending.push_back({die, origin, line[w], edit[w], now, &a, index[w]});
                else throw Unknown{};
            }
        }
        for (const auto& p : pending) {
            std::size_t at = p.origin;
            const Coordinates* found = nullptr;
            for (int hops = 0; hops < 16 && !found; ++hops) {
                const auto k = std::ranges::lower_bound(known, at, {}, &Coordinates::die);
                if (k != known.end() && k->die == at) found = &*k;
                else if (const auto o = origins.find(at); o != origins.end()) at = o->second;
                else break;
            }
            if (!found) throw Unknown{};
            settle(found->file, p.line, p.edit, p.now, p.die, p.abbreviation, p.index);
        }
        last = table.last;
        for (const auto& [code, entries] : shared) {
            std::map<std::vector<std::int64_t>, std::vector<std::size_t>> groups;
            for (const auto& [at, x] : entries) groups[x.lines].push_back(at);
            // The most common lines stay with the code.
            const auto main = std::ranges::max_element(groups, {}, [](const auto& g) { return g.second.size(); });
            const auto* a = entries.begin()->second.abbreviation;
            for (std::size_t k = 0; k < main->first.size(); ++k)
                if (main->first[k] >= 0 && main->first[k] != a->attributes[k].constant)
                    edits.push_back({abbrevAt + a->attributes[k].at, 0, a->attributes[k].length, static_cast<std::uint64_t>(main->first[k]), true});
            for (auto g = groups.begin(); g != groups.end(); ++g)
                for (auto at : g->second) {
                    if (g == main && !rewrites.contains(at)) continue;
                    auto& x = rewrites.try_emplace(at, Rewrite{a, {}}).first->second;
                    for (std::size_t k = 0; k < g->first.size(); ++k)
                        if (g->first[k] >= 0) x.lines[k] = static_cast<std::uint64_t>(g->first[k]);
                }
        }
        // One unit and its abbreviations, in DWARF 5.
        if (!rewrites.empty() && (version != 5 || start != 0 || end != d.size() || table.end + 1 != ad.size())) throw Unknown{};
        c.at = end;
    }
    for (const auto& x : edits) {
        if (x.size == 1) e.bytes[x.at] = static_cast<char>(x.value);
        else if (x.size == 2) store(e.bytes, x.at, static_cast<std::uint16_t>(x.value));
        else if (x.size == 4) store(e.bytes, x.at, static_cast<std::uint32_t>(x.value));
        else storeLeb(e.bytes, x.at, x.length, x.value, x.isSigned);
    }
    if (!rewrites.empty()) rewrite(e, info, abbrev, rewrites, last);
    return !edits.empty() || !rewrites.empty();
}

}  // namespace

bool definesAny(const std::string& object, const std::vector<fp::Body>& functions) {
    auto bytes = platform::readFile(platform::fromUtf8(object));
    if (!bytes) return true;
    // How the name is spelled inside a mangled one.
    std::vector<std::pair<std::string, std::string>> wanted;
    for (const auto& f : functions) {
        const std::string& n = f.special ? f.scope : f.name;
        const std::string mangled = std::to_string(n.size()) + n;
        if (f.special && f.name == f.scope) {  // A::A(), A::~A(), A<T>::A(), an ABI tag
            for (const char* next : {"C", "D", "I", "B"}) wanted.emplace_back(n, mangled + next);
        } else {
            wanted.emplace_back(n, mangled);
        }
    }
    try {
        const Elf e(std::move(*bytes));
        bool any = false;
        for (std::size_t i = 1; i < e.sections.size(); ++i) {
            if (e.sections[i].type != 2) continue;
            any = true;
            const auto symbols = e.data(i), names = e.data(e.sections[i].link);
            for (std::size_t at = 24; at + 24 <= symbols.size(); at += 24) {
                if (load<std::uint16_t>(symbols, at + 6) == 0) continue;  // undefined
                Cursor c{names, load<std::uint32_t>(symbols, at)};
                const auto name = c.string();
                for (const auto& [plain, mangled] : wanted)
                    if (name.contains(mangled) || name == plain) return true;
            }
        }
        return !any;
    } catch (const Unknown&) {
        return true;
    }
}

std::optional<std::vector<std::pair<std::string, std::string>>> moveLines(const std::string& object, const std::string& dwo,
                                                                          const std::string& directory, const std::vector<LineMove>& moves) {
    std::vector<std::pair<std::string, std::string>> out;
    auto bytes = platform::readFile(platform::fromUtf8(object));
    if (!bytes) return std::nullopt;
    try {
        Elf e(std::move(*bytes));
        const auto info = e.find(".debug_info"), lines = e.find(".debug_line");
        if (!info && !lines) return out;  // no debug information
        if (!lines) throw Unknown{};
        for (const auto& s : e.sections)
            if (s.name.starts_with(".debug_macro") || s.name.starts_with(".debug_types") || s.name.starts_with(".gnu.debuglto") ||
                (s.name.starts_with(".debug_line.") && s.name != ".debug_line.dwo"))
                throw Unknown{};
        const auto d = e.data(lines);
        const LineUnit u = lineUnit(e, lines, 0, directory, moves);
        if (u.end != d.size()) throw Unknown{};
        FileMap files = u.files;
        bool changed = false;
        if (const auto own = e.find(".debug_line.dwo")) files = lineUnit(e, own, 0, directory, moves).files;
        if (std::ranges::none_of(files, [](const auto* m) { return m; }) && std::ranges::none_of(u.files, [](const auto* m) { return m; }))
            return out;  // it has nothing of these files

        std::vector<std::pair<std::size_t, std::size_t>> places;
        bool rows = false;
        std::string program = moveProgram(d, u, rows, places);
        changed |= moveDeclarations(e, false, u.files);
        changed |= moveDeclarations(e, true, files);
        if (rows) {
            store(program, 0, static_cast<std::uint32_t>(program.size() - 4));
            if (const auto r = e.relocations(lines)) {
                std::unordered_map<std::uint64_t, std::uint64_t> to(places.begin(), places.end());
                for (std::size_t at = e.sections[r].offset, end = at + e.sections[r].size; at + 24 <= end; at += 24) {
                    const auto offset = load<std::uint64_t>(e.bytes, at);
                    if (offset < u.program) continue;
                    const auto it = to.find(offset);
                    if (it == to.end()) throw Unknown{};
                    store<std::uint64_t>(e.bytes, at, it->second);
                }
            }
            replaceSection(e, lines, program);
            changed = true;
        }
        if (changed) out.emplace_back(object, std::move(e.bytes));
        if (!dwo.empty()) {
            auto more = platform::readFile(platform::fromUtf8(dwo));
            if (!more) return std::nullopt;
            Elf split(std::move(*more));
            if (moveDeclarations(split, true, files)) out.emplace_back(dwo, std::move(split.bytes));
        }
        return out;
    } catch (const Unknown& u) {
        diag::debug("moving lines in {}: stopped at {}:{}", object, u.at.file_name(), u.at.line());
        return std::nullopt;
    }
}

}  // namespace cmakeplus::exec
