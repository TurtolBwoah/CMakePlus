#include <cmakeplus/exec/shared_functions.hpp>

#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace cmakeplus::exec {

namespace {

struct Section {
    std::uint32_t name, type;
    std::uint64_t flags, addr, offset, size;
    std::uint32_t link, info;
    std::uint64_t align, entry;
};
struct Symbol {
    std::uint32_t name;
    std::uint8_t info, other;
    std::uint16_t section;
    std::uint64_t value, size;
};
struct Relocation {
    std::uint64_t offset, info;
    std::int64_t addend;
};
static_assert(sizeof(Section) == 64 && sizeof(Symbol) == 24 && sizeof(Relocation) == 24);

constexpr std::uint32_t kSymtab = 2, kRela = 4, kInitArray = 14, kGroup = 17, kSymtabShndx = 18;
constexpr std::uint64_t kAlloc = 2, kExec = 4;
constexpr std::uint8_t kLocal = 0, kWeak = 2;              // bindings
constexpr std::uint8_t kObject = 1, kFunc = 2, kSect = 3;  // types
constexpr std::uint32_t kAbs64 = 1, kPc32 = 2, kPlt32 = 4;  // R_X86_64_*
constexpr std::uint32_t kArmAbs64 = 257;                   // R_AARCH64_ABS64
constexpr std::uint16_t kX86_64 = 62;

// An ELF file as tables; out-of-range parts read as empty.
struct Elf {
    std::string_view d;
    std::uint16_t machine = 0;
    std::vector<Section> sections;
    std::vector<Symbol> symbols;
    std::vector<std::uint32_t> sectionOf;  // of each symbol; 0: none
    std::string_view names, sectionNames;

    template <class T>
    [[nodiscard]] T at(std::uint64_t off) const {
        T v{};
        if (off <= d.size() && d.size() - off >= sizeof(T)) std::memcpy(&v, d.data() + off, sizeof(T));
        return v;
    }
    [[nodiscard]] std::string_view bytes(const Section& s) const {
        return s.offset <= d.size() && s.size <= d.size() - s.offset ? d.substr(s.offset, s.size) : std::string_view();
    }
    template <class T>
    [[nodiscard]] std::vector<T> table(const Section& s) const {
        const auto b = bytes(s);
        std::vector<T> v(b.size() / sizeof(T));
        if (!v.empty()) std::memcpy(v.data(), b.data(), v.size() * sizeof(T));
        return v;
    }
    static std::string_view text(std::string_view from, std::uint32_t off) {
        if (off >= from.size()) return {};
        from.remove_prefix(off);
        return from.substr(0, from.find('\0'));
    }
};

std::optional<Elf> readElf(std::string_view d) {
    // 64-bit, little-endian, relocatable
    if (d.size() < 64 || !d.starts_with(std::string_view("\x7f" "ELF\x02\x01", 6))) return std::nullopt;
    Elf e;
    e.d = d;
    if (e.at<std::uint16_t>(16) != 1) return std::nullopt;
    e.machine = e.at<std::uint16_t>(18);
    const auto table = e.at<std::uint64_t>(40);
    const auto first = e.at<Section>(table);
    std::uint64_t count = e.at<std::uint16_t>(60);
    std::uint32_t nameTable = e.at<std::uint16_t>(62);
    if (count == 0) count = first.size;
    if (nameTable == 0xffff) nameTable = first.link;
    if (table > d.size() || count > (d.size() - table) / sizeof(Section)) return std::nullopt;
    Section all{};
    all.offset = table;
    all.size = count * sizeof(Section);
    e.sections = e.table<Section>(all);
    if (nameTable < count) e.sectionNames = e.bytes(e.sections[nameTable]);
    std::vector<std::uint32_t> extended;
    for (const auto& s : e.sections) {
        if (s.type == kSymtab) {
            e.symbols = e.table<Symbol>(s);
            if (s.link < count) e.names = e.bytes(e.sections[s.link]);
        }
        if (s.type == kSymtabShndx) extended = e.table<std::uint32_t>(s);
    }
    e.sectionOf.resize(e.symbols.size());
    for (std::size_t i = 0; i < e.symbols.size(); ++i) {
        std::uint32_t s = e.symbols[i].section;
        if (s == 0xffff && i < extended.size()) s = extended[i];
        else if (s >= 0xff00) s = 0;  // absolute, common
        e.sectionOf[i] = s < count ? s : 0;
    }
    return e;
}

std::uint8_t binding(const Symbol& s) { return s.info >> 4; }
std::uint8_t type(const Symbol& s) { return s.info & 15; }

void parallel(std::size_t n, const std::function<void(std::size_t)>& fn) {
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;  // not jthread: libc++ 18 lacks it
    for (std::size_t t = 0; t < std::min<std::size_t>(n, std::max(1u, platform::hardwareConcurrency())); ++t)
        pool.emplace_back([&] {
            for (std::size_t i; (i = next++) < n;) fn(i);
        });
    for (auto& t : pool) t.join();
}

std::filesystem::path objectFile(const graph::Graph& g, std::uint32_t action) {
    return platform::fromUtf8(g.artifact(g.actions()[action].outputs.front()).path);
}

}  // namespace

std::optional<ObjectCode> readObjectCode(std::string_view bytes) {
    const auto elf = readElf(bytes);
    if (!elf) return std::nullopt;
    const Elf& e = *elf;
    ObjectCode o;
    o.nodes.emplace_back();
    std::vector<std::uint32_t> group(e.sections.size());  // section -> node
    for (const auto& s : e.sections) {
        const auto name = Elf::text(e.sectionNames, s.name);
        o.initializers |= s.type == kInitArray || name.starts_with(".ctors");
        if (s.type != kGroup) continue;
        const auto members = e.table<std::uint32_t>(s);
        if (members.empty() || !(members[0] & 1) || s.info >= e.symbols.size()) continue;  // GRP_COMDAT
        for (std::size_t i = 1; i < members.size(); ++i)
            if (members[i] < group.size()) group[members[i]] = static_cast<std::uint32_t>(o.nodes.size());
        o.nodes.emplace_back().name = Elf::text(e.names, e.symbols[s.info].name);
    }
    // Static functions and variables are compiled only when something uses them, too.
    struct Range {
        std::uint64_t begin, end;
        std::uint32_t node;
    };
    std::vector<std::vector<Range>> locals(e.sections.size());
    std::vector<bool> data(o.nodes.size());
    for (std::size_t i = 1; i < e.symbols.size(); ++i) {
        const auto& s = e.symbols[i];
        const auto in = e.sectionOf[i];
        if (!in) continue;
        if (const auto n = group[in]) {
            if (binding(s) == kWeak && type(s) == kFunc) {
                const auto name = Elf::text(e.names, s.name);
                if (name.starts_with("_ZTh") || name.starts_with("_ZTv") || name.starts_with("_ZTc")) data[n] = true;  // thunks go with a vtable
                o.nodes[n].functions.emplace_back(name);
                o.nodes[n].size += s.size;
            } else if (binding(s) != kLocal) {
                data[n] = true;  // a variable, vtable or the like, which every user defines
            }
        } else if (binding(s) == kLocal && (type(s) == kFunc || type(s) == kObject) && s.size) {
            locals[in].push_back({s.value, s.value + s.size, static_cast<std::uint32_t>(o.nodes.size())});
            o.nodes.emplace_back();
        }
    }
    for (std::size_t n = 1; n < data.size(); ++n) o.nodes[n].shareable = !data[n] && !o.nodes[n].functions.empty();
    for (auto& v : locals) std::ranges::sort(v, {}, &Range::begin);
    const auto rangeAt = [&](std::uint32_t section, std::uint64_t off) -> const Range* {
        const auto& v = locals[section];
        const auto it = std::ranges::upper_bound(v, off, {}, &Range::begin);
        return it != v.begin() && off < std::prev(it)->end ? &*std::prev(it) : nullptr;
    };
    const auto nodeAt = [&](std::uint32_t section, std::uint64_t off) -> std::uint32_t {
        if (group[section]) return group[section];
        const auto* r = rangeAt(section, off);
        return r ? r->node : 0;
    };
    const auto addUse = [&](std::uint32_t from, std::uint32_t to) {
        if (to && to != from) o.nodes[from].uses.push_back(to);
    };
    for (const auto& s : e.sections) {
        if (s.type != kRela || s.info >= e.sections.size() || !(e.sections[s.info].flags & kAlloc)) continue;
        if (Elf::text(e.sectionNames, e.sections[s.info].name) == ".eh_frame") continue;  // names every function
        for (const auto& r : e.table<Relocation>(s)) {
            const auto y = static_cast<std::size_t>(r.info >> 32);
            if (y >= e.symbols.size() || !e.sectionOf[y]) continue;
            std::uint64_t to = e.symbols[y].value;
            const auto kind = static_cast<std::uint32_t>(r.info);
            const bool code = e.sections[s.info].flags & kExec;
            // A switch's jump table belongs to the function that it points into.
            if (!code && kind != kAbs64 && kind != kArmAbs64 && (e.sections[e.sectionOf[y]].flags & kExec)) continue;
            if (type(e.symbols[y]) == kSect) {
                to += static_cast<std::uint64_t>(r.addend);
                if (e.machine == kX86_64 && (kind == kPc32 || kind == kPlt32)) to += 4;  // relative to the end of the field
            }
            if (const auto* in = rangeAt(e.sectionOf[y], to); !code && in && in->begin != to && (e.sections[e.sectionOf[y]].flags & kExec)) continue;
            addUse(nodeAt(s.info, r.offset), nodeAt(e.sectionOf[y], to));
        }
    }
    // The assembler resolves uses within one section and leaves no relocation:
    // look for calls and address loads that land on the start of a function.
    // One missed only makes a function look unused, which costs a bit of sharing.
    // shortcut: x86-64 only; elsewhere the static functions of an object own nothing.
    if (e.machine == kX86_64)
        for (std::uint32_t s = 1; s < e.sections.size(); ++s) {
            if (locals[s].empty() || !(e.sections[s].flags & kExec)) continue;
            const auto code = e.bytes(e.sections[s]);
            const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(code[at]); };
            // mov, cmp or imul with a one-byte offset and a constant: `mov dword [rbp - 24], 16` ends like a call.
            const auto constant = [&](std::size_t modrm) {
                const auto op = byte(modrm - 1);
                return (byte(modrm) & 0xC0) == 0x40 && (op == 0xC7 || op == 0x81 || op == 0x69);
            };
            for (std::size_t p = 4; p + 4 <= code.size(); ++p) {
                const bool call = byte(p - 1) == 0xE8 && !constant(p - 2) && !constant(p - 3);
                const bool lea = byte(p - 2) == 0x8D && (byte(p - 1) & 0xC7) == 0x05;
                if (!call && !lea) continue;
                std::int32_t rel = 0;
                std::memcpy(&rel, code.data() + p, 4);
                const auto to = static_cast<std::uint64_t>(static_cast<std::int64_t>(p) + 4 + rel);
                const auto* r = rel && to < code.size() ? rangeAt(s, to) : nullptr;
                if (r && r->begin == to) addUse(nodeAt(s, p), r->node);
            }
        }
    for (auto& n : o.nodes) {
        std::ranges::sort(n.uses);
        n.uses.erase(std::ranges::unique(n.uses).begin(), n.uses.end());
    }
    return o;
}

std::vector<std::vector<std::string>> chooseOwners(const std::vector<ObjectCode>& objects, bool archived) {
    // Walk every object from what it always emits. The first to reach a
    // function owns it and goes on into what that function uses; the others
    // stop there. So a function that an owner reached is one it still emits.
    // The object with the least code so far goes first, to spread the work.
    std::unordered_map<std::string_view, std::uint32_t> copies, owner;
    for (const auto& o : objects)
        for (const auto& n : o.nodes)
            if (n.shareable) ++copies[n.name];
    std::vector<std::vector<std::string>> out(objects.size());
    std::vector<std::uint64_t> load(objects.size());
    std::vector<std::deque<std::uint32_t>> todo(objects.size());
    std::vector<std::vector<bool>> seen(objects.size());
    std::set<std::pair<std::uint64_t, std::uint32_t>> next;
    for (std::uint32_t i = 0; i < objects.size(); ++i) {
        // Taking an object out of a static library for one function must not
        // bring code into the program that runs before main.
        if (objects[i].nodes.empty() || (archived && objects[i].initializers)) continue;
        seen[i].resize(objects[i].nodes.size());
        seen[i][0] = true;
        todo[i].push_back(0);
        next.emplace(0, i);
    }
    while (!next.empty()) {
        const auto i = next.begin()->second;
        next.erase(next.begin());
        const auto k = todo[i].front();
        todo[i].pop_front();
        const auto& n = objects[i].nodes[k];
        const bool mine = !n.shareable || owner.emplace(n.name, i).first->second == i;
        if (mine) {
            if (n.shareable && copies[n.name] > 1) out[i].insert(out[i].end(), n.functions.begin(), n.functions.end());
            load[i] += n.size;
            for (const auto u : n.uses)
                if (!seen[i][u]) {
                    seen[i][u] = true;
                    todo[i].push_back(u);
                }
        }
        if (!todo[i].empty()) next.emplace(load[i], i);
    }
    return out;
}

graph::FunctionsByObject shareFunctions(const graph::Graph& g) {
    graph::FunctionsByObject out;
    for (const auto& group : graph::shareGroups(g.actions(), g.artifacts(), g.meta())) {
        std::vector<ObjectCode> objects(group.compiles.size());
        parallel(objects.size(), [&](std::size_t i) {
            if (const auto bytes = platform::readFile(objectFile(g, group.compiles[i])))
                if (auto o = readObjectCode(*bytes)) objects[i] = std::move(*o);
        });
        const auto owned = chooseOwners(objects, group.archived);
        for (std::size_t i = 0; i < owned.size(); ++i) {
            if (owned[i].empty()) continue;
            auto& hashes = out[graph::shareName(g.actions()[group.compiles[i]], g.artifacts(), g.meta())];
            for (const auto& f : owned[i]) hashes.push_back(graph::functionHash(f));
            std::ranges::sort(hashes);
        }
    }
    return out;
}

bool repairSharedFunctions(const graph::Graph& g, model::SharedFunctions& shared, std::int64_t sinceNs) {
    struct Seen {
        bool written = false, read = false, initializers = false;
        std::unordered_set<std::uint64_t> defined, used;
    };
    bool changed = false;
    for (const auto& group : graph::shareGroups(g.actions(), g.artifacts(), g.meta())) {
        std::vector<Seen> objects(group.compiles.size());
        const auto read = [&](std::size_t i) {
            const auto bytes = platform::readFile(objectFile(g, group.compiles[i]));
            const auto e = bytes ? readElf(*bytes) : std::nullopt;
            auto& o = objects[i];
            o.read = true;
            if (!e) return;
            o.initializers = std::ranges::any_of(e->sections, [&](const Section& s) {
                return s.type == kInitArray || Elf::text(e->sectionNames, s.name).starts_with(".ctors");
            });
            for (std::size_t s = 1; s < e->symbols.size(); ++s)
                if (binding(e->symbols[s]) != kLocal)
                    (e->symbols[s].section ? o.defined : o.used).insert(graph::functionHash(Elf::text(e->names, e->symbols[s].name)));
        };
        const auto name = [&](std::size_t i) { return graph::shareName(g.actions()[group.compiles[i]], g.artifacts(), g.meta()); };
        std::unordered_set<std::uint64_t> listed, lost;
        for (std::size_t i = 0; i < objects.size(); ++i) {
            const auto st = platform::statFile(objectFile(g, group.compiles[i]));
            objects[i].written = st.exists && st.mtimeNs >= sinceNs;
            if (const auto it = shared.owned.find(name(i)); it != shared.owned.end()) listed.insert(it->second.begin(), it->second.end());
        }
        if (listed.empty() || std::ranges::none_of(objects, &Seen::written)) continue;
        parallel(objects.size(), [&](std::size_t i) {
            if (objects[i].written) read(i);
        });
        // Lost before, or now: the owner's own code no longer uses it.
        std::set<std::string> names;
        for (std::size_t i = 0; i < objects.size(); ++i) names.insert(name(i));
        for (const auto& [object, hashes] : shared.kept)
            if (names.contains(object)) lost.insert(hashes.begin(), hashes.end());
        const auto before = lost.size();
        for (std::size_t i = 0; i < objects.size(); ++i)
            if (const auto it = shared.owned.find(name(i)); objects[i].written && it != shared.owned.end())
                for (const auto h : it->second)
                    if ((!objects[i].defined.contains(h) || (group.archived && objects[i].initializers)) && lost.insert(h).second)
                        shared.kept[name(i)].push_back(h);  // remembers it, for later users
        if (lost.size() > before)
            parallel(objects.size(), [&](std::size_t i) {
                if (!objects[i].read) read(i);
            });
        for (std::size_t i = 0; i < objects.size(); ++i) {
            if (std::ranges::none_of(objects[i].used, [&](std::uint64_t h) { return lost.contains(h); })) continue;
            // All of them: what a kept function uses may be lost as well.
            auto& kept = shared.kept[name(i)];
            const auto had = kept.size();
            kept.insert(kept.end(), lost.begin(), lost.end());
            std::ranges::sort(kept);
            kept.erase(std::ranges::unique(kept).begin(), kept.end());
            changed |= kept.size() != had;
        }
    }
    return changed;
}

}  // namespace cmakeplus::exec
