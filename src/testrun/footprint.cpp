#include <cmakeplus/testrun/footprint.hpp>

#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/breakpoints.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace cmakeplus::testrun {

namespace {

std::uint64_t shortHash(std::string_view bytes) {
    const auto h = fp::hashBytes(bytes);
    std::uint64_t v = 0;
    std::memcpy(&v, h.bytes.data(), sizeof v);
    return v;
}

// A name only this object knows. `kind` keeps sections and symbols apart.
std::uint64_t localId(std::string_view object, char kind, std::string_view name) {
    std::string s(object);
    s += '\0';
    s += kind;
    s += name;
    return shortHash(s);
}

template <class T>
T load(std::string_view b, std::uint64_t off) {
    T v{};
    if (off <= b.size() && b.size() - off >= sizeof v) std::memcpy(&v, b.data() + off, sizeof v);
    return v;
}

struct Section {
    std::string_view name, data;  // data: empty for zeroed memory
    std::uint32_t type = 0, link = 0, info = 0;
    std::uint64_t flags = 0, size = 0, entrySize = 0;
    [[nodiscard]] bool loaded() const { return (flags & 2) != 0; }
    [[nodiscard]] bool code() const { return (flags & 4) != 0; }
    [[nodiscard]] bool merged() const { return (flags & 0x10) != 0; }
    [[nodiscard]] bool strings() const { return (flags & 0x20) != 0; }
};

struct Symbol {
    std::string_view name;
    std::uint32_t section = 0;  // 0: undefined
    std::uint8_t type = 0, bind = 0;
    std::uint64_t value = 0, size = 0;
};

struct Relocation {
    std::uint64_t at = 0;
    std::uint32_t type = 0, symbol = 0;
    std::int64_t addend = 0;
};

std::vector<Section> readSections(std::string_view b) {
    std::vector<Section> out;
    const auto table = load<std::uint64_t>(b, 40);
    std::uint64_t count = load<std::uint16_t>(b, 60);
    std::uint32_t names = load<std::uint16_t>(b, 62);
    if (count == 0) count = load<std::uint64_t>(b, table + 32);
    if (names == 0xFFFF) names = load<std::uint32_t>(b, table + 40);
    if (table > b.size() || count > (b.size() - table) / 64) return out;
    std::vector<std::uint32_t> nameAt;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t h = table + i * 64;
        Section s;
        nameAt.push_back(load<std::uint32_t>(b, h));
        s.type = load<std::uint32_t>(b, h + 4);
        s.flags = load<std::uint64_t>(b, h + 8);
        const auto off = load<std::uint64_t>(b, h + 24);
        s.size = load<std::uint64_t>(b, h + 32);
        s.link = load<std::uint32_t>(b, h + 40);
        s.info = load<std::uint32_t>(b, h + 44);
        s.entrySize = load<std::uint64_t>(b, h + 56);
        if (s.type != 8 /* SHT_NOBITS */) {
            if (off > b.size() || s.size > b.size() - off) return {};
            s.data = b.substr(off, s.size);
        }
        out.push_back(s);
    }
    if (names >= out.size()) return {};
    const auto strings = out[names].data;
    for (std::uint64_t i = 0; i < count; ++i)
        if (nameAt[i] < strings.size()) out[i].name = strings.substr(nameAt[i], strings.find('\0', nameAt[i]) - nameAt[i]);
    return out;
}

std::vector<Symbol> readSymbols(const std::vector<Section>& sections, std::uint32_t tableType) {
    std::vector<Symbol> out;
    for (std::size_t t = 0; t < sections.size(); ++t) {
        const Section& table = sections[t];
        if (table.type != tableType || table.link >= sections.size()) continue;
        const auto strings = sections[table.link].data;
        std::string_view wide;  // section numbers above 65279
        for (const auto& s : sections)
            if (s.type == 18 /* SHT_SYMTAB_SHNDX */ && s.link == t) wide = s.data;
        for (std::uint64_t i = 0; i < table.data.size() / 24; ++i) {
            const auto e = table.data.substr(i * 24, 24);
            Symbol s;
            const auto name = load<std::uint32_t>(e, 0);
            if (name < strings.size()) s.name = strings.substr(name, strings.find('\0', name) - name);
            const auto info = static_cast<std::uint8_t>(e[4]);
            s.type = info & 15;
            s.bind = info >> 4;
            s.section = load<std::uint16_t>(e, 6);
            if (s.section == 0xFFFF) s.section = load<std::uint32_t>(wide, i * 4);
            else if (s.section >= 0xFF00) s.section = s.section == 0xFFF2 ? 0xFFFFFFF2 : 0xFFFFFFF1;  // common, absolute
            s.value = load<std::uint64_t>(e, 8);
            s.size = load<std::uint64_t>(e, 16);
            out.push_back(s);
        }
        break;
    }
    return out;
}

constexpr std::uint8_t kFunc = 2, kSectionSymbol = 3, kFileSymbol = 4, kIfunc = 10;

// Whether the field's value is relative to the end of the instruction it is in.
bool relativeToNext(std::uint32_t type) {
    switch (type) {
        case 2: case 4: case 9: case 19: case 20: case 22: case 24: case 26: case 34: case 41: case 42: case 43: case 44: case 45: return true;
        default: return false;
    }
}

bool padding(std::string_view gap) {
    // The bytes of the no-ops that assemblers fill with.
    return gap.find_first_not_of(std::string_view("\x90\xCC\x66\x2E\x0F\x1F\x84\x00\x40\x44\x80", 11)) == std::string_view::npos;
}

class Reader {
public:
    Reader(std::string_view bytes, std::string_view object) : object_(object), sections_(readSections(bytes)) {}

    std::optional<ObjectCode> read() {
        if (sections_.empty()) return std::nullopt;
        if (std::ranges::any_of(sections_, [](const Section& s) { return s.name.starts_with(".gnu.lto_"); })) return std::nullopt;
        symbols_ = readSymbols(sections_, 2);
        relocations_.resize(sections_.size());
        for (const auto& s : sections_) {
            if (s.type != 4 /* SHT_RELA */ || s.info >= sections_.size()) continue;
            auto& to = relocations_[s.info];
            for (std::uint64_t i = 0; i < s.data.size() / 24; ++i) {
                const auto info = load<std::uint64_t>(s.data, i * 24 + 8);
                to.push_back({load<std::uint64_t>(s.data, i * 24), static_cast<std::uint32_t>(info), static_cast<std::uint32_t>(info >> 32),
                              load<std::int64_t>(s.data, i * 24 + 16)});
            }
            if (!std::ranges::is_sorted(to, {}, &Relocation::at)) std::ranges::stable_sort(to, {}, &Relocation::at);
        }
        ids_.reserve(symbols_.size());
        units_.resize(sections_.size());
        for (std::uint32_t i = 0; i < symbols_.size(); ++i) {
            const Symbol& s = symbols_[i];
            const bool named = s.type != kSectionSymbol && s.type != kFileSymbol && !s.name.empty();
            ids_.push_back(!named ? 0 : s.bind == 0 ? localId(object_, 's', s.name) : symbolId(s.name));
            if (!named || s.size == 0 || s.section == 0 || s.section >= sections_.size()) continue;
            const Section& in = sections_[s.section];
            if (!in.loaded() || s.value > in.size || s.size > in.size - s.value) continue;
            if (in.code() ? s.type == kFunc || s.type == kIfunc : true) units_[s.section].push_back(i);
        }
        for (auto& u : units_)
            std::ranges::sort(u, [&](std::uint32_t a, std::uint32_t b) {
                const Symbol &x = symbols_[a], &y = symbols_[b];
                return x.value != y.value ? x.value < y.value : x.size != y.size ? x.size > y.size : x.name < y.name;
            });
        if (!readExceptionTables()) return std::nullopt;

        std::string root;
        for (std::uint32_t s = 0; s < sections_.size(); ++s) {
            const Section& in = sections_[s];
            if (!in.loaded() || in.name.starts_with(".eh_frame") || in.name.starts_with(".gcc_except_table") || in.type == 7 /* SHT_NOTE */) continue;
            if (in.merged()) continue;  // its entries count where they are used
            std::uint64_t covered = 0;
            bool loose = false;
            for (const auto u : units_[s]) {
                const Symbol& sym = symbols_[u];
                if (sym.value > covered) loose |= isLoose(in, covered, sym.value);
                covered = std::max(covered, sym.value + sym.size);
                define(ids_[u], s, sym.value, sym.size, in.code(), sym.bind == 0 ? shortHash(sym.name) : 0);
            }
            if (covered < in.size) loose |= isLoose(in, covered, in.size);
            if (!loose) continue;
            const auto id = localId(object_, 'c', in.name);
            define(id, s, 0, in.size, false, 0);
            // Code without a name, tables that the start-up code walks through, and
            // those that __start_<section> finds.
            const bool found = in.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string_view::npos;
            if (in.code() || found || in.name.starts_with(".init") || in.name.starts_with(".preinit") || in.name.starts_with(".ctors") ||
                in.name.starts_with(".fini") || in.name.starts_with(".dtors"))
                rootRefs_.push_back({id, true});
        }
        if (!rootRefs_.empty()) {
            out_.root = localId(object_, 'r', "");
            ObjectCode::Definition d{*out_.root, 0, 1, static_cast<std::uint32_t>(out_.references.size()), 0, false, false};
            out_.references.insert(out_.references.end(), rootRefs_.begin(), rootRefs_.end());
            d.lastRef = static_cast<std::uint32_t>(out_.references.size());
            out_.definitions.push_back(d);
        }
        return std::move(out_);
    }

private:
    static bool isLoose(const Section& in, std::uint64_t from, std::uint64_t to) {
        if (in.data.empty()) return false;
        const auto gap = in.data.substr(from, to - from);
        return in.code() ? !padding(gap) : in.name.starts_with(".init") || in.name.starts_with(".fini") || in.name.starts_with(".preinit") || in.name.starts_with(".ctors") ||
                                               in.name.starts_with(".dtors") || !in.name.starts_with('.') || to - from >= 32 || gap.find_first_not_of('\0') != std::string_view::npos ||
                                               from == 0;
    }

    // The symbol whose code or data holds this place, or nullopt.
    std::optional<std::uint32_t> unitAt(std::uint32_t section, std::uint64_t off) const {
        const auto& u = units_[section];
        auto it = std::ranges::upper_bound(u, off, {}, [&](std::uint32_t i) { return symbols_[i].value; });
        if (it == u.begin()) return std::nullopt;
        const std::uint64_t start = symbols_[*--it].value;
        while (it != u.begin() && symbols_[*(it - 1)].value == start) --it;  // the first of its aliases
        if (off - start >= symbols_[*it].size) return std::nullopt;
        return *it;
    }

    // FDEs name a function and its exception table.
    bool readExceptionTables() {
        for (std::uint32_t s = 0; s < sections_.size(); ++s) {
            if (sections_[s].name != ".eh_frame") continue;
            const auto b = sections_[s].data;
            const auto& rels = relocations_[s];
            auto r = rels.begin();
            for (std::uint64_t at = 0; at + 4 <= b.size();) {
                const auto length = load<std::uint32_t>(b, at);
                if (length == 0) break;
                if (length == 0xFFFFFFFF || length > b.size() - at - 4) return false;
                const std::uint64_t end = at + 4 + length;
                std::optional<std::pair<std::uint32_t, std::uint64_t>> function, table;
                const bool describes = load<std::uint32_t>(b, at + 4) != 0;
                for (; r != rels.end() && r->at < end; ++r) {
                    if (!describes || r->symbol >= symbols_.size()) continue;
                    const Symbol& sym = symbols_[r->symbol];
                    if (sym.section == 0 || sym.section >= sections_.size()) continue;
                    const std::pair place{sym.section, sym.value + static_cast<std::uint64_t>(r->addend)};
                    if (r->at == at + 8) function = place;
                    else if (sections_[sym.section].name.starts_with(".gcc_except_table")) table = place;
                }
                if (function && table) {
                    tableOf_[*function] = *table;
                    tableStarts_.insert(*table);
                }
                at = end;
            }
        }
        return true;
    }

    void define(std::uint64_t id, std::uint32_t section, std::uint64_t from, std::uint64_t size, bool code, std::uint64_t localName) {
        ObjectCode::Definition d;
        d.id = id;
        d.localName = localName;
        d.code = code;
        d.firstRef = static_cast<std::uint32_t>(out_.references.size());
        readsProgram_ = false;
        buffer_.clear();
        put(size);
        put(sections_[section].flags);
        describe(section, from, size, code);
        if (code)
            if (const auto t = tableOf_.find({section, from}); t != tableOf_.end()) {
                const auto [s, start] = t->second;
                const auto next = tableStarts_.upper_bound(t->second);
                const std::uint64_t end = next != tableStarts_.end() && next->first == s ? next->second : sections_[s].size;
                if (start <= end) describe(s, start, end - start, false);
            }
        d.content = shortHash(buffer_);
        d.lastRef = static_cast<std::uint32_t>(out_.references.size());
        d.readsProgram = readsProgram_;
        out_.definitions.push_back(d);
    }

    void put(std::uint64_t v) { buffer_.append(reinterpret_cast<const char*>(&v), sizeof v); }

    void describe(std::uint32_t section, std::uint64_t from, std::uint64_t size, bool code) {
        const Section& in = sections_[section];
        const std::size_t start = buffer_.size();
        if (!in.data.empty()) buffer_ += in.data.substr(from, size);
        const auto& rels = relocations_[section];
        auto r = std::ranges::lower_bound(rels, from, {}, &Relocation::at);
        const auto first = r;
        for (; r != rels.end() && r->at < from + size; ++r) {
            put(r->at - from);
            put(r->type);
            refer(*r, in, code);
        }
        // The assembler itself fills in calls within a section: say to what.
        if (!code || units_[section].size() < 2 || in.data.empty()) return;
        auto known = first;
        for (std::uint64_t p = from; p + 5 <= from + size; ++p) {
            const auto op = static_cast<std::uint8_t>(in.data[p]), next = static_cast<std::uint8_t>(in.data[p + 1]);
            const std::uint64_t field = op == 0xE8 || op == 0xE9 ? p + 1 : (op == 0x0F && (next & 0xF0) == 0x80) || (op == 0x8D && (next & 0xC7) == 5) ? p + 2 : 0;
            if (field == 0 || field + 4 > from + size) continue;
            while (known != r && known->at < field) ++known;
            if (known != r && known->at == field) continue;
            const std::uint64_t to = field + 4 + static_cast<std::uint64_t>(std::int64_t{load<std::int32_t>(in.data, field)});
            if (to >= from && to < from + size) continue;
            const auto unit = to < in.size ? unitAt(section, to) : std::nullopt;
            if (!unit || symbols_[*unit].value != to) continue;
            std::memset(buffer_.data() + start + (field - from), 0, 4);
            put(field - from);
            put(ids_[*unit]);
            out_.references.push_back({ids_[*unit], symbols_[*unit].name.contains(".cold")});
        }
    }

    void text(std::string_view s) {
        buffer_ += s;
        buffer_ += '\0';
        readsProgram_ |= s.contains("/proc/self") || s.contains("/proc/%");
    }

    // The entry of a section of strings or constants at `off`.
    void entry(const Section& in, std::uint64_t off) {
        if (off >= in.data.size()) return put(off);
        const std::uint64_t each = std::max<std::uint64_t>(in.entrySize, 1);
        if (!in.strings()) return text(in.data.substr(off / each * each, each));
        if (each == 1) return text(in.data.substr(off, in.data.find('\0', off) - off));
        std::uint64_t end = off;
        while (end + each <= in.data.size() && in.data.substr(end, each).find_first_not_of('\0') != std::string_view::npos) end += each;
        text(in.data.substr(off, end - off));
    }

    void refer(const Relocation& r, const Section& from, bool code) {
        if (r.symbol >= symbols_.size()) return put(r.symbol);
        const Symbol& sym = symbols_[r.symbol];
        const bool relative = relativeToNext(r.type);
        if (sym.bind != 0 || sym.section == 0 || sym.section >= sections_.size()) {
            put(ids_[r.symbol]);
            put(static_cast<std::uint64_t>(r.addend));
            const bool start = code ? r.addend == (relative ? -4 : 0) : true;
            const bool optional = sym.bind == 2 && sym.section == 0;  // nothing yet, perhaps
            if (ids_[r.symbol]) out_.references.push_back({ids_[r.symbol], !start || optional});
            return;
        }
        const Section& in = sections_[sym.section];
        std::uint64_t to = sym.value + static_cast<std::uint64_t>(r.addend);
        if (code && relative) to += 4;
        if (in.merged()) {
            put(1);
            entry(in, to);
            // An instruction that ends in a constant has its address 1, 2 or 4 bytes further on.
            if (code && relative && !(r.at >= 2 && static_cast<std::uint8_t>(from.data[r.at - 2]) == 0x8D))
                for (const int more : {1, 2, 4}) entry(in, to + static_cast<std::uint64_t>(more));
            return;
        }
        const auto unit = unitAt(sym.section, to);
        const std::uint64_t id = unit ? ids_[*unit] : localId(object_, 'c', in.name);
        put(id);
        put(unit ? to - symbols_[*unit].value : to);
        out_.references.push_back({id, unit && in.code() && ((code && to != symbols_[*unit].value) || symbols_[*unit].name.contains(".cold"))});
    }

    std::string_view object_;
    std::vector<Section> sections_;
    std::vector<Symbol> symbols_;
    std::vector<std::vector<Relocation>> relocations_;  // by section
    std::vector<std::vector<std::uint32_t>> units_;      // by section: its named parts, sorted
    std::vector<std::uint64_t> ids_;                     // by symbol
    std::map<std::pair<std::uint32_t, std::uint64_t>, std::pair<std::uint32_t, std::uint64_t>> tableOf_;
    std::set<std::pair<std::uint32_t, std::uint64_t>> tableStarts_;
    std::vector<ObjectCode::Reference> rootRefs_;
    std::string buffer_;
    bool readsProgram_ = false;
    ObjectCode out_;
};

bool isElf(std::string_view b, std::uint16_t type) {
    return b.size() > 64 && b.starts_with("\x7f" "ELF\x02\x01") && (type == 0 || load<std::uint16_t>(b, 16) == type) && load<std::uint16_t>(b, 18) == 62;
}

}  // namespace

std::uint64_t symbolId(std::string_view name) { return shortHash(name); }

std::optional<ObjectCode> readObjectCode(std::string_view bytes, std::string_view name) {
    if (!isElf(bytes, 1)) return std::nullopt;
    return Reader(bytes, name).read();
}

struct Footprints::State {
    const graph::Graph* g = nullptr;
    struct Program {
        std::vector<std::uint32_t> objects;  // sorted
        std::string linked;  // how, with what else, and which names it shares with shared libraries
    };
    std::map<std::string, Program> programs;  // by target; absent: cannot tell
    std::map<std::string, std::uint32_t> objectIndex;
    std::vector<std::optional<ObjectCode>> objects;
    struct Place {
        std::uint64_t id = 0;
        std::uint32_t object = 0, definition = 0;
    };
    std::vector<Place> byId, byLocalName;  // sorted

    template <class F>
    static void each(const std::vector<Place>& places, std::uint64_t id, const Program& p, F&& f) {
        for (auto it = std::ranges::lower_bound(places, id, {}, &Place::id); it != places.end() && it->id == id; ++it)
            if (std::ranges::binary_search(p.objects, it->object)) f(*it);
    }
};

Footprint Footprint::load(const std::filesystem::path& file) {
    Footprint f;
    const auto text = platform::readFile(file);
    if (!text) return f;
    const auto first = text->find('\n'), second = first == std::string::npos ? first : text->find('\n', first + 1);
    if (second == std::string::npos || (text->size() - second - 1) % sizeof(std::uint64_t) != 0 || text->size() == second + 1) return f;
    f.functions.resize((text->size() - second - 1) / sizeof(std::uint64_t));
    std::memcpy(f.functions.data(), text->data() + second + 1, text->size() - second - 1);
    f.state = text->substr(0, first);
    f.rest = text->substr(first + 1, second - first - 1);
    return f;
}

diag::Result<void> Footprint::save(const std::filesystem::path& file) const {
    std::string text = state + '\n' + rest + '\n';
    text.append(reinterpret_cast<const char*>(functions.data()), functions.size() * sizeof(std::uint64_t));
    return platform::atomicWriteUnflushed(file, text);
}

bool Footprints::usable(const std::string& target) const {
    const auto targets = s_->g->targets();
    const auto t = std::ranges::find(targets, target, &graph::TargetInfo::name);
    if (!platform::hasBreakpoints() || t == targets.end()) return false;
    const auto link = s_->g->producerOf(t->primaryOutput);
    return link.valid() && std::ranges::none_of(s_->g->action(link).argv, [](const std::string& a) { return a.starts_with("-fsanitize"); });
}

Footprints::Footprints(const graph::Graph& g) : s_(std::make_unique<State>()) { s_->g = &g; }
Footprints::~Footprints() = default;

void Footprints::load(std::span<const std::string> targets) {
    State& s = *s_;
    const graph::Graph& g = *s.g;
    std::vector<std::string> files;
    std::map<std::string, std::string> others;  // content of libraries that no step makes
    std::vector<std::pair<std::string, State::Program>> found;
    for (std::uint32_t t = 0; t < g.targets().size(); ++t) {
        const auto& target = g.targets()[t];
        if (std::ranges::find(targets, target.name) == targets.end() || s.programs.contains(target.name)) continue;
        const auto linkId = g.producerOf(target.primaryOutput);
        if (!linkId.valid()) continue;
        const auto& link = g.action(linkId);
        State::Program p;
        fp::Hasher how;
        how.field("link", link.identity);
        bool ok = link.kind == graph::ActionKind::Link;
        std::set<std::uint32_t> objects;
        const auto visit = [&](auto&& self, const graph::Action& step) -> void {
            for (const auto id : step.inputs) {
                const std::string& path = g.artifact(id).path;
                const auto producer = g.producerOf(id);
                if (!producer.valid()) {
                    auto [it, fresh] = others.try_emplace(path);
                    if (fresh)
                        if (const auto h = fp::hashFile(platform::fromUtf8(path))) it->second = h->hex();
                    ok = ok && !it->second.empty();
                    how.field(path, it->second);
                    continue;
                }
                const auto& a = g.action(producer);
                if (a.kind == graph::ActionKind::Archive) {
                    self(self, a);
                } else if (a.kind == graph::ActionKind::Compile) {
                    const auto [it, fresh] = s.objectIndex.try_emplace(path, static_cast<std::uint32_t>(s.objectIndex.size()));
                    if (fresh) files.push_back(path);
                    objects.insert(it->second);
                } else {
                    ok = false;  // a shared library of the project
                }
            }
        };
        visit(visit, link);
        if (!ok) continue;
        p.objects.assign(objects.begin(), objects.end());
        const auto program = platform::readFile(platform::fromUtf8(g.artifact(target.primaryOutput).path));
        if (!program || !isElf(*program, 0)) continue;
        std::vector<std::string_view> names;
        const auto sections = readSections(*program);
        for (const auto& sym : readSymbols(sections, 11 /* SHT_DYNSYM */))
            if (sym.section != 0) names.push_back(sym.name);  // those that shared libraries may use instead of their own
        std::ranges::sort(names);
        for (const auto n : names) how.field("name", n);
        p.linked = how.finish().hex();
        found.emplace_back(target.name, std::move(p));
    }
    const std::size_t before = s.objects.size();
    s.objects.resize(before + files.size());
    platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            if (const auto bytes = platform::readFile(platform::fromUtf8(files[i])))
                s.objects[before + i] = readObjectCode(*bytes, fp::relativeTo(files[i], g.meta().root, false));
    }, 1);
    for (auto& [name, p] : found)
        if (std::ranges::all_of(p.objects, [&](std::uint32_t o) { return s.objects[o].has_value(); })) s.programs.emplace(name, std::move(p));
    for (std::size_t o = before; o < s.objects.size(); ++o) {
        if (!s.objects[o]) continue;
        const auto& defs = s.objects[o]->definitions;
        for (std::uint32_t d = 0; d < defs.size(); ++d) {
            s.byId.push_back({defs[d].id, static_cast<std::uint32_t>(o), d});
            if (defs[d].localName) s.byLocalName.push_back({defs[d].localName, static_cast<std::uint32_t>(o), d});
        }
    }
    std::ranges::sort(s.byId, {}, &State::Place::id);
    std::ranges::sort(s.byLocalName, {}, &State::Place::id);
}

Footprint Footprints::of(const std::string& target, std::span<const std::string> names) const {
    Footprint out;
    const auto p = s_->programs.find(target);
    if (p == s_->programs.end() || names.empty()) return out;
    for (const auto& n : names) {
        if (n == "?") return {};
        const auto id = symbolId(n);
        bool known = false;
        State::each(s_->byId, id, p->second, [&](const State::Place&) { known = true; });
        if (known) out.functions.push_back(id);
        State::each(s_->byLocalName, id, p->second, [&](const State::Place& at) {
            out.functions.push_back(s_->objects[at.object]->definitions[at.definition].id);
        });
    }
    std::ranges::sort(out.functions);
    out.functions.erase(std::ranges::unique(out.functions).begin(), out.functions.end());
    out.state = stateOf(target, out.functions);
    return out;
}

std::string Footprints::stateOf(const std::string& target, std::span<const std::uint64_t> functions) const {
    const auto found = s_->programs.find(target);
    if (found == s_->programs.end()) return {};
    const State::Program& p = found->second;
    std::vector<std::uint64_t> todo(functions.begin(), functions.end());
    std::unordered_set<std::uint64_t> seen(functions.begin(), functions.end());
    for (const auto o : p.objects)
        if (const auto& root = s_->objects[o]->root; root && seen.insert(*root).second) todo.push_back(*root);
    std::vector<std::array<std::uint64_t, 2>> contents;
    bool readsProgram = false;
    while (!todo.empty()) {
        const std::uint64_t id = todo.back();
        todo.pop_back();
        // Several objects can define an inline function; which copy the linker takes does not matter.
        State::each(s_->byId, id, p, [&](const State::Place& at) {
            const auto& code = *s_->objects[at.object];
            const auto& d = code.definitions[at.definition];
            contents.push_back({id, d.content});
            readsProgram |= d.readsProgram;
            for (auto r = d.firstRef; r < d.lastRef; ++r) {
                const auto& ref = code.references[r];
                if (seen.contains(ref.id)) continue;
                // A function that is only called was entered, or its code does not matter.
                bool visit = ref.inside, any = false;
                if (!visit) State::each(s_->byId, ref.id, p, [&](const State::Place& to) {
                    any = true;
                    visit |= !s_->objects[to.object]->definitions[to.definition].code;
                });
                if (!visit) continue;
                seen.insert(ref.id);
                todo.push_back(ref.id);
            }
        });
        if (contents.empty() || contents.back()[0] != id) contents.push_back({id, 0});  // defined nowhere
    }
    if (readsProgram) return {};
    std::ranges::sort(contents);
    contents.erase(std::ranges::unique(contents).begin(), contents.end());
    fp::Hasher h;
    h.field("linked", p.linked);
    h.field("contents", std::as_bytes(std::span(contents)));
    return h.finish().hex();
}

}  // namespace cmakeplus::testrun
