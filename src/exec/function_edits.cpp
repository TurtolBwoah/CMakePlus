#include <kestrel/exec/function_edits.hpp>

#include "elf_object.hpp"

#include <kestrel/cache/cache.hpp>
#include <kestrel/diag/log.hpp>
#include <kestrel/exec/object_lines.hpp>
#include <kestrel/fp/path.hpp>
#include <kestrel/fp/tokens.hpp>
#include <kestrel/platform/fs.hpp>
#include <kestrel/platform/process.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace kestrel::exec {

namespace fs = std::filesystem;
using namespace elf;

namespace {

std::vector<std::string_view> split(std::string_view s, char by) {
    std::vector<std::string_view> out;
    while (!s.empty()) {
        const auto end = std::min(s.find(by), s.size());
        if (end) out.push_back(s.substr(0, end));
        s.remove_prefix(std::min(end + 1, s.size()));
    }
    return out;
}

template <class T>
bool number(std::string_view s, T& v) {
    return std::from_chars(s.data(), s.data() + s.size(), v).ptr == s.data() + s.size() && !s.empty();
}

}  // namespace

std::optional<SourceFunctions> readSourceFunctions(std::string_view record) {
    SourceFunctions out;
    bool complete = false;
    for (const auto line : split(record, '\n')) {
        const auto w = split(line, ' ');
        complete = line == "end";
        if (complete) break;
        if (w.size() == 5 && w[0] == "F") {
            auto& f = out.functions.emplace_back();
            if (!number(w[1], f.name) || !number(w[2], f.body) || !number(w[3], f.end)) return std::nullopt;
            f.editable = w[4] == "1";
        } else if (w.size() == 2 && w[0] == "U") {
            out.watched.emplace_back(w[1]);
        } else if (w.size() == 3 && w[0] == "Q") {
            out.quiet.emplace(w[1], w[2] == "1");
        } else if (w.size() == 2 && (w[0] == "P" || w[0] == "N")) {
            if (!number(w[1], (w[0] == "P" ? out.lines : out.counters).emplace_back())) return std::nullopt;
        } else {
            return std::nullopt;
        }
    }
    if (!complete) return std::nullopt;
    std::ranges::sort(out.functions, {}, &SourceFunctions::Function::body);
    return out;
}

std::optional<FunctionEdit> findFunctionEdit(std::string_view before, std::string_view after, const SourceFunctions& known) {
    const auto a = fp::tokenize(before), b = fp::tokenize(after);
    if (!a || !b || a->empty()) return std::nullopt;
    const auto offset = [](std::string_view text, const fp::Token& t) { return static_cast<std::size_t>(t.text.data() - text.data()); };
    // The token of the old text that starts there; a->size(): none does.
    const auto at = [&](std::size_t where) {
        const auto it = std::ranges::lower_bound(*a, where, {}, [&](const fp::Token& t) { return offset(before, t); });
        return it != a->end() && offset(before, *it) == where ? static_cast<std::size_t>(it - a->begin()) : a->size();
    };
    const auto same = [&](std::size_t i, std::size_t j) {
        return j < b->size() && (*a)[i].text == (*b)[j].text && (*a)[i].first == (*b)[j].first;
    };

    FunctionEdit e;
    e.lines.resize(a->back().line + 1U);
    std::vector<bool> kept(e.lines.size()), broken(e.lines.size());
    const auto keep = [&](std::size_t i, std::size_t j) {
        const auto &x = (*a)[i], &y = (*b)[j];
        if (x.col != y.col || (kept[x.line] && e.lines[x.line] != y.line)) broken[x.line] = true;
        kept[x.line] = true;
        e.lines[x.line] = y.line;
    };
    // Whether something in [from, to) uses its line number and that is another one now.
    const auto lineMoved = [&](std::size_t from, std::size_t to, std::ptrdiff_t by) {
        for (auto p = std::ranges::lower_bound(known.lines, from); p != known.lines.end() && *p < to; ++p) {
            const auto t = at(*p);
            if (t == a->size() || (*a)[t].line != (*b)[t + static_cast<std::size_t>(by)].line) return true;
        }
        return false;
    };

    const auto unfit = [&](std::size_t token, const char* why) {
        diag::debug("a changed function: line {} {}", (*a)[std::min(token, a->size() - 1)].line, why);
        return std::nullopt;
    };
    std::size_t i = 0, j = 0, done = 0;  // done: the offset up to which `before` is compared
    const auto frame = [&](std::size_t to) {
        const std::size_t from = i;
        for (; i < to; ++i, ++j) {
            if (!same(i, j)) return false;
            keep(i, j);
        }
        return from == to || !lineMoved(done, offset(before, (*a)[to - 1]) + 1, static_cast<std::ptrdiff_t>(j - i));
    };
    for (const auto& f : known.functions) {
        if (f.body < done) continue;  // inside the one before
        const auto open = at(f.body), close = f.end ? at(f.end - 1) : a->size(), name = at(f.name);
        if (open == a->size() || close == a->size() || name >= open || name < i || (*a)[open].text != "{" || (*a)[close].text != "}") return unfit(i, "is not as recorded");
        if (!frame(open) || !same(open, j)) return unfit(i, "changed, or its line number is used outside functions");
        const std::size_t nameNow = name + (j - i);
        std::size_t n = 0;
        while (open + n <= close && same(open + n, j + n) && (*a)[open + n].col == (*b)[j + n].col) ++n;
        if (open + n > close && !lineMoved(f.body, f.end, static_cast<std::ptrdiff_t>(j - i))) {
            for (; i <= close; ++i, ++j) keep(i, j);
            done = f.end;
            continue;
        }
        if (!f.editable) return unfit(name, "is in a template or the like");
        const auto counter = std::ranges::lower_bound(known.counters, f.body);
        if (counter != known.counters.end() && *counter < f.end) return unfit(open, "uses __COUNTER__");
        // Its end in the new text: where the braces are even, if that gives the known end in the old one.
        const auto even = [](const std::vector<fp::Token>& t, std::size_t at, std::string& directives) {
            for (std::size_t depth = 0; at < t.size(); ++at) {
                if (t[at].first && t[at].text == "#") {
                    do (directives += t[at].text) += ' ';
                    while (++at < t.size() && !t[at].first);
                    --at;
                } else if (t[at].text == "{") {
                    ++depth;
                } else if (t[at].text == "}" && --depth == 0) {
                    break;
                }
            }
            return at;
        };
        std::string directives, directivesNow;
        if (even(*a, open, directives) != close || directives.contains("# line")) return unfit(open, "has unusual braces");
        const std::size_t last = even(*b, j, directivesNow);
        if (last == b->size() || directives != directivesNow) return unfit(open, "has other preprocessor lines");
        std::set<std::string_view> before, now;
        for (std::size_t k = open; k <= close; ++k) before.insert((*a)[k].text);
        for (std::size_t k = j; k <= last; ++k) now.insert((*b)[k].text);
        for (const auto& w : known.watched) {
            if (before.contains(w) && !now.contains(w)) return unfit(open, "may have the last use of something");
            if (now.contains(w) && !before.contains(w)) e.used.push_back(w);
        }
        const auto start = (*b)[j].line;
        const std::size_t from = offset(after, (*b)[nameNow]), to = offset(after, (*b)[last]) + 1;
        e.functions.emplace_back(from, to);
        e.size += to - from;
        e.old.emplace_back((*a)[name].line, (*a)[close].line);
        // The code that was there stays, unused: its lines are those of the function's start.
        for (auto l = (*a)[open].line; l <= (*a)[close].line; ++l)
            if (!kept[l]) e.lines[l] = start;
        i = close + 1;
        j = last + 1;
        done = f.end;
    }
    if (!frame(a->size()) || j != b->size()) return unfit(i, "changed, or its line number is used outside functions");
    for (std::size_t l = 0; l < broken.size(); ++l)
        if (broken[l]) e.lines[l] = 0;
    return e;
}

std::optional<std::string> moveMessages(std::string_view output, std::string_view source, const FunctionEdit& edit) {
    std::string out;
    bool ours = false;  // the lines of code that follow are from the source
    while (!output.empty()) {
        const auto end = std::min(output.find('\n'), output.size() - 1) + 1;
        const auto line = output.substr(0, end);
        output.remove_prefix(end);
        // `path:12:3: warning: ...`, or `   12 | code` below it. Colors may stand around both.
        std::size_t at = 0;
        const auto skipColors = [&] {
            while (line.substr(at).starts_with("\x1b[")) at = std::min(line.find('m', at), line.size() - 1) + 1;
        };
        skipColors();
        const auto digits = [&](std::size_t from) { return std::min(line.find_first_not_of("0123456789", from), line.size()); };
        std::size_t from = std::string_view::npos;
        // Another message: the source's name anywhere in it (`In file included from a.cpp:1:`), or another file's.
        if (const auto name = line.find(source); name != std::string_view::npos && line.substr(name + source.size()).starts_with(':') && digits(name + source.size() + 1) > name + source.size() + 1) {
            from = name + source.size() + 1;
            ours = name == at;
        } else if (const auto code = std::min(line.find_first_not_of(' ', at), line.size()); digits(code) > code && line.substr(digits(code)).starts_with(" |")) {
            if (ours) from = code;
        } else if (line.substr(digits(std::min(line.find(':'), line.size() - 1) + 1)).starts_with(':')) {
            ours = false;
        }
        std::uint32_t n = 0;
        if (from == std::string_view::npos) {
            out += line;
            continue;
        }
        const auto to = digits(from);
        if (!number(line.substr(from, to - from), n) || n >= edit.lines.size() || !edit.lines[n]) return std::nullopt;
        if (std::ranges::any_of(edit.old, [&](const auto& o) { return n >= o.first && n <= o.second; })) return std::nullopt;
        const auto now = std::to_string(edit.lines[n]);
        std::string before(line.substr(0, from));
        // Clang writes the number of a line of code in five places.
        while (line.substr(to).starts_with(" |") && before.ends_with(' ') && before.size() + now.size() > to) before.pop_back();
        if (line.substr(to).starts_with(" |") && before.size() + now.size() < to) before.append(to - before.size() - now.size(), ' ');
        out += before + now + std::string(line.substr(to));
    }
    return out;
}

namespace {

constexpr std::uint32_t kRela = 4, kNoBits = 8, kGroup = 17;
constexpr std::uint64_t kInGroup = 0x200;

struct Symbol {
    std::string_view name;
    std::uint8_t info = 0, other = 0;
    std::uint16_t section = 0;
    std::uint64_t value = 0, size = 0;

    [[nodiscard]] bool local() const { return info >> 4 == 0; }
    [[nodiscard]] int type() const { return info & 15; }
    [[nodiscard]] bool defined() const { return section != 0; }
    [[nodiscard]] bool inSection() const { return section != 0 && section < 0xff00; }
};

struct Object {
    Elf file;
    std::size_t table = 0;
    std::vector<Symbol> symbols;

    explicit Object(std::string bytes) : file(std::move(bytes)) {
        if (load<std::uint16_t>(file.bytes, 18) != 62) throw Unknown{};  // x86-64
        for (std::size_t i = 1; i < file.sections.size(); ++i) {
            if (file.sections[i].type == 18) throw Unknown{};  // more sections than a symbol can name
            if (file.sections[i].type != 2) continue;
            if (table) throw Unknown{};
            table = i;
        }
        if (!table) throw Unknown{};
        const auto d = file.data(table), names = file.data(file.sections[table].link);
        for (std::size_t at = 0; at + 24 <= d.size(); at += 24) {
            Cursor c{names, load<std::uint32_t>(d, at)};
            symbols.push_back({c.string(), load<std::uint8_t>(d, at + 4), load<std::uint8_t>(d, at + 5), load<std::uint16_t>(d, at + 6),
                               load<std::uint64_t>(d, at + 8), load<std::uint64_t>(d, at + 16)});
        }
    }
};

struct NewSection {
    std::string name;
    Section header;
    std::string data;
};
struct NewSymbol {
    std::string name;
    Symbol symbol;
};

std::string objectBytes(const std::vector<NewSection>& sections, std::uint16_t names, std::string_view elfHeader) {
    std::string out(elfHeader.substr(0, 64)), table;
    for (const auto& s : sections) {
        const std::uint64_t align = std::max<std::uint64_t>(1, s.header.align);
        if (align > 1 << 20) throw Unknown{};
        out.resize((out.size() + align - 1) / align * align);
        std::string h(64, '\0');
        store(h, 4, s.header.type);
        store(h, 8, s.header.flags);
        if (s.header.type) store<std::uint64_t>(h, 24, out.size());
        store<std::uint64_t>(h, 32, s.header.type == kNoBits ? s.header.size : s.data.size());
        store(h, 40, s.header.link);
        store(h, 44, s.header.info);
        store(h, 48, s.header.align);
        store(h, 56, s.header.entry);
        table += h;
        out += s.data;
    }
    // Section names: a table of their own at the end.
    std::string strings(1, '\0');
    for (std::size_t i = 1; i < sections.size(); ++i) {
        store(table, i * 64, static_cast<std::uint32_t>(strings.size()));
        strings += sections[i].name;
        strings += '\0';
    }
    store<std::uint64_t>(table, names * std::size_t{64} + 24, out.size());
    store<std::uint64_t>(table, names * std::size_t{64} + 32, strings.size());
    out += strings;
    out.resize((out.size() + 7) / 8 * 8);
    store<std::uint64_t>(out, 40, out.size());
    store(out, 60, static_cast<std::uint16_t>(sections.size()));
    store(out, 62, names);
    return out + table;
}

// Whether a function of the patch may throw, `calls` being what each may throw because of.
bool mayThrow(std::string_view name, const std::unordered_map<std::string_view, std::vector<std::string_view>>& calls,
              const QuietFunctions& quiet, std::unordered_set<std::string_view>& seen) {
    if (!seen.insert(name).second) return false;
    const auto it = calls.find(name);
    return it != calls.end() && std::ranges::any_of(it->second, [&](std::string_view n) {
        return !quiet.contains(n) && (!calls.contains(n) || mayThrow(n, calls, quiet, seen));
    });
}

std::string merged(std::string object, std::string patchBytes, std::string_view names, const QuietFunctions& quiet) {
    std::vector<std::vector<std::string_view>> changed;
    std::unordered_set<std::string_view> changedNames, skipped, inside, numbered;
    std::unordered_map<std::string_view, std::string_view> twins;
    std::unordered_map<std::string_view, std::vector<std::string_view>> calls;
    bool complete = false;
    for (const auto line : split(names, '\n')) {
        auto w = split(line, ' ');
        complete = line == "end";
        if (complete) break;
        if (w.size() < 2) throw Unknown{};
        if (w[0] == "T") {
            calls[w[1]].assign(w.begin() + 2, w.end());
            continue;
        }
        if (w.size() == 2 && (w[0] == "O" || w[0] == "L")) {
            (w[0] == "O" ? inside : numbered).insert(w[1]);
            continue;
        }
        if (w[0] == "A" && w.size() == 3) {
            twins[w[1]] = w[2];
            twins[w[2]] = w[1];
            continue;
        }
        const bool parsed = w[0] == "C";
        if (!parsed && w[0] != "S") throw Unknown{};  // "N": __COUNTER__ may be in a changed function
        w.erase(w.begin());
        (parsed ? changedNames : skipped).insert(w.begin(), w.end());
        if (parsed) changed.push_back(std::move(w));
    }
    if (!complete || changed.empty()) throw Unknown{};
    // Their callers would let the exception through without cleaning up.
    for (const auto n : changedNames)
        if (const auto q = quiet.find(n); q != quiet.end() && q->second)
            if (std::unordered_set<std::string_view> seen; mayThrow(n, calls, quiet, seen)) throw Unknown{};

    const Object base(std::move(object)), patch(std::move(patchBytes));
    const auto& bs = base.file.sections;
    const auto& ps = patch.file.sections;

    // Names in the base. 0: more than one local symbol has it.
    std::unordered_map<std::string_view, std::uint32_t> known;
    for (std::uint32_t i = 1; i < base.symbols.size(); ++i) {
        const auto& s = base.symbols[i];
        if (s.name.empty() || s.type() == 3 || s.type() == 4) continue;
        if (const auto [it, added] = known.try_emplace(s.name, i); !added) it->second = 0;
    }
    const auto inBase = [&](std::string_view name) -> std::uint32_t {
        const auto it = known.find(name);
        if (it == known.end()) return 0;
        if (!it->second) throw Unknown{};
        return it->second;
    };
    // What belongs to a changed function, and what the compiler numbers.
    const auto own = [&](std::string_view n) {
        if (n.starts_with("_Z")) n = n.substr(0, n.find('.'));  // `.resume` of a coroutine
        return n.starts_with(".L") || n.starts_with("__cxx_") || n.starts_with("_GLOBAL__") || changedNames.contains(n) || inside.contains(n);
    };

    // Which sections of the patch the changed functions lead to.
    std::vector<std::size_t> relocations(ps.size());
    for (std::size_t i = 1; i < ps.size(); ++i)
        if (ps[i].type == kRela) relocations.at(ps[i].info) = i;
    std::vector<std::uint32_t> named(ps.size());  // the one thing in a section, by symbol
    for (std::uint32_t i = 1; i < patch.symbols.size(); ++i) {
        const auto& s = patch.symbols[i];
        if (s.inSection() && s.value == 0 && s.type() != 3 && !s.name.empty()) named.at(s.section) = i;
    }
    // The base's symbol that a patch's stands for; 0: it stands for itself.
    const auto inBaseFor = [&](const Symbol& s) -> std::uint32_t {
        if (own(s.name) && !changedNames.contains(s.name)) {
            if (s.defined() && !s.local() && inBase(s.name)) throw Unknown{};  // both have it for all to see
            return 0;
        }
        auto k = inBase(s.name);
        if (const auto twin = twins.find(s.name); !k && !s.defined() && twin != twins.end()) k = inBase(twin->second);
        return k && (base.symbols[k].defined() || !s.defined()) ? k : 0;
    };
    // What a relocation of the patch refers to: the thing in the section that it names. Not
    // for a place inside a function, as a switch's table has them.
    const auto thing = [&](std::string_view d, std::size_t at) -> std::uint32_t {
        const auto index = load<std::uint32_t>(d, at + 12);
        const auto& s = patch.symbols.at(index);
        if (s.type() != 3 || !s.inSection() || !named[s.section]) return index;
        const auto type = load<std::uint32_t>(d, at + 8);
        const auto addend = load<std::int64_t>(d, at + 16);
        const bool entry = addend == (type == 2 || type == 4 ? -4 : 0);  // R_X86_64_PC32, PLT32
        return !(ps[s.section].flags & 4) || entry ? named[s.section] : index;
    };
    std::vector<bool> reached(ps.size());
    std::vector<std::size_t> next;
    const auto reach = [&](std::size_t section) {
        if (!reached.at(section)) next.push_back(section);
        reached[section] = true;
    };
    for (const auto& s : patch.symbols)
        if (s.inSection() && changedNames.contains(s.name)) reach(s.section);
    if (next.empty()) throw Unknown{};
    std::unordered_set<std::uint32_t> needed;
    while (!next.empty()) {
        const auto section = next.back();
        next.pop_back();
        if (!relocations[section]) continue;
        const auto d = patch.file.data(relocations[section]);
        for (std::size_t at = 0; at + 24 <= d.size(); at += 24) {
            const auto index = load<std::uint32_t>(d, at + 12);
            const auto* s = &patch.symbols.at(thing(d, at));
            needed.insert(index);
            if (numbered.contains(s->name)) {
                diag::debug("a changed function: uses {}", s->name);
                throw Unknown{};
            }
            if (!s->name.empty() && inBaseFor(*s)) continue;
            if (s->inSection()) reach(s->section);
            else if (skipped.contains(s->name) || s->name.starts_with("_ZL") || s->name.contains("_GLOBAL__N_1")) {
                diag::debug("a changed function: nothing has {} yet", s->name);
                throw Unknown{};
            }
        }
    }
    // Variables that start with code, unless the base has them.
    for (std::size_t i = 1; i < ps.size(); ++i)
        if (ps[i].type == kGroup) {
            const auto members = patch.file.data(i);
            for (std::size_t at = 4; at + 4 <= members.size(); at += 4)
                if (ps.at(load<std::uint32_t>(members, at)).type == 14 && !inBase(patch.symbols.at(ps[i].info).name)) throw Unknown{};
        }

    std::vector<NewSection> sections;
    for (std::size_t i = 0; i < bs.size(); ++i) {
        const bool data = i && bs[i].type && bs[i].type != kNoBits;
        sections.push_back({std::string(bs[i].name), bs[i], data ? std::string(base.file.data(i)) : std::string()});
        if (bs[i].name == ".llvm_addrsig") {  // numbers of symbols, which change
            sections.back().header = {};
            sections.back().header.align = 1;
            sections.back().header.type = 1;
            sections.back().header.flags = 0x80000000;  // SHF_EXCLUDE
            sections.back().data.clear();
            sections.back().name = ".kestrel";
        }
    }
    std::vector<std::uint32_t> to(ps.size());  // the patch's sections in the new object
    const auto dropped = [&](std::size_t i) {
        const auto& s = ps[i];
        return i == 0 || i == patch.table || s.type == 3 || s.type == 14 || s.name == ".llvm_addrsig" || s.name == ".comment" || s.name == ".note.GNU-stack" ||
               s.name == ".note.gnu.property";
    };
    // Debug information goes into the section that the base has for it: the linker's index expects one.
    std::vector<std::uint64_t> after(ps.size());
    std::vector<bool> appended(ps.size());
    for (std::size_t i = 1; i < ps.size(); ++i) {
        const auto old = ps[i].name.starts_with(".debug_") && ps[i].type != kRela ? base.file.find(ps[i].name) : 0;
        if (!old) continue;
        auto& d = sections[old].data;
        const auto align = std::max<std::uint64_t>(1, ps[i].align);
        if (align > 16 || ps[i].flags & kInGroup || bs[old].entry != ps[i].entry || bs[old].align < ps[i].align) throw Unknown{};
        d.resize((d.size() + align - 1) / align * align);
        after[i] = d.size();
        d += patch.file.data(i);
        to[i] = static_cast<std::uint32_t>(old);
        appended[i] = true;
    }
    for (std::size_t i = 1; i < ps.size(); ++i) {
        // (String tables of type 3 are only those of the symbols and sections.)
        if (appended[i] || dropped(i) || (ps[i].type == kRela && (dropped(ps[i].info) || appended[ps[i].info]))) continue;
        to[i] = static_cast<std::uint32_t>(sections.size());
        sections.push_back({std::string(ps[i].name), ps[i], ps[i].type == kNoBits ? std::string() : std::string(patch.file.data(i))});
    }
    if (sections.size() >= 0xff00) throw Unknown{};

    // Symbols: the base's in their order, the patch's after them, local ones first.
    std::vector<NewSymbol> locals, globals;
    std::vector<std::uint64_t> fromBase(base.symbols.size()), fromPatch(patch.symbols.size());  // 1 + index; the top bit: of the globals
    constexpr std::uint64_t kGlobal = std::uint64_t{1} << 32;
    const auto add = [&](const Symbol& s, bool local) {
        auto& list = local ? locals : globals;
        list.push_back({std::string(s.name), s});
        return (local ? 0 : kGlobal) + list.size();
    };
    std::unordered_map<std::uint32_t, std::uint64_t> sectionSymbol;  // of the base
    for (std::size_t i = 0; i < base.symbols.size(); ++i) {
        fromBase[i] = add(base.symbols[i], base.symbols[i].local());
        if (base.symbols[i].type() == 3) sectionSymbol.try_emplace(base.symbols[i].section, fromBase[i]);
    }
    std::unordered_map<std::string_view, std::uint64_t> newCode;  // of the changed functions that the base has, too
    for (std::uint32_t i = 1; i < patch.symbols.size(); ++i) {
        Symbol s = patch.symbols[i];
        if (s.type() == 4) continue;  // the file's name
        if (s.type() == 3 && !to.at(s.section)) continue;
        if (s.inSection() && !to.at(s.section)) throw Unknown{};
        if (s.inSection() && appended[s.section]) {  // relocations add `after` themselves
            if (s.type() != 3) throw Unknown{};
            auto& own = sectionSymbol[to[s.section]];
            if (!own) {
                s.section = static_cast<std::uint16_t>(to[s.section]);
                own = add(s, true);
            }
            fromPatch[i] = own;
            continue;
        }
        if (s.inSection()) s.section = static_cast<std::uint16_t>(to[s.section]);
        const std::uint32_t k = s.type() == 3 || s.name.empty() ? 0 : inBaseFor(patch.symbols[i]);
        if (k) {
            fromPatch[i] = fromBase[k];
            if (s.defined() && changedNames.contains(s.name)) {
                s.info &= 15;  // local
                s.other = 0;
                newCode[s.name] = add(s, true);
            }
            continue;
        }
        if (const auto old = s.name.empty() || s.type() == 3 || own(s.name) ? 0 : inBase(s.name)) {
            // The base only refers to it.
            if (base.symbols[old].local()) throw Unknown{};
            globals[(fromBase[old] & ~kGlobal) - 1].symbol = s;
            fromPatch[i] = fromBase[old];
            continue;
        }
        // Not even the base has its code, and nothing that runs needs it.
        if (!s.defined() && !needed.contains(i) && s.info >> 4 == 1) s.info = static_cast<std::uint8_t>(0x20 | s.type());
        fromPatch[i] = add(s, s.local());
    }
    const auto number = [&](std::uint64_t v) {
        if (!v) throw Unknown{};
        return static_cast<std::uint32_t>(v & kGlobal ? locals.size() + (v & ~kGlobal) - 1 : v - 1);
    };

    // The old code jumps to the new one.
    std::vector<std::size_t> baseRelocations(bs.size());
    for (std::size_t i = 1; i < bs.size(); ++i)
        if (bs[i].type == kRela) baseRelocations.at(bs[i].info) = i;
    struct Jump {
        std::size_t section;
        std::uint64_t at, target;
    };
    std::vector<Jump> jumps;
    for (const auto& f : changed) {
        bool any = false;
        for (const auto n : f) {
            const auto k = inBase(n);
            const bool here = k && base.symbols[k].defined();
            const auto code = newCode.find(n);
            any |= here || std::ranges::any_of(patch.symbols, [&](const Symbol& s) { return s.defined() && s.name == n; });
            if (!here) continue;
            const auto& s = base.symbols[k];
            if (code == newCode.end() || s.type() != 2 || !s.inSection() || s.size < 5) throw Unknown{};
            jumps.push_back({s.section, s.value, code->second});
        }
        if (!any) throw Unknown{};
    }
    std::vector<std::uint64_t> taken;
    for (std::size_t n = 0; n < jumps.size(); ++n) {
        const auto& j = jumps[n];
        for (std::size_t m = 0; m < n; ++m)  // two names for the same code
            if (jumps[m].section == j.section && jumps[m].at == j.at) throw Unknown{};
        auto& code = sections[j.section].data;
        store<std::uint8_t>(code, j.at, 0xe9);
        store<std::uint32_t>(code, j.at + 1, 0);
        if (const auto r = baseRelocations[j.section]) {
            const auto d = base.file.data(r);
            for (std::size_t at = 0; at + 24 <= d.size(); at += 24)
                if (const auto where = load<std::uint64_t>(d, at); where >= j.at && where < j.at + 5) throw Unknown{};
        }
    }

    // Now that all symbols have their numbers.
    const auto relocationsOf = [&](std::size_t of) {
        auto& r = baseRelocations[of];
        if (r) return r;
        r = sections.size();
        NewSection s{".rela" + sections[of].name, {}, {}};
        s.header.type = kRela;
        s.header.link = static_cast<std::uint32_t>(base.table);
        s.header.info = static_cast<std::uint32_t>(of);
        s.header.align = 8;
        s.header.entry = 24;
        s.header.flags = 0x40 | (sections[of].header.flags & kInGroup);
        for (std::size_t g = 1; g < bs.size() && s.header.flags & kInGroup; ++g) {
            if (bs[g].type != kGroup) continue;
            auto& d = sections[g].data;
            for (std::size_t at = 4, end = d.size(); at + 4 <= end; at += 4)
                if (load<std::uint32_t>(d, at) == of) {
                    d.resize(end + 4);
                    store(d, end, static_cast<std::uint32_t>(r));
                }
        }
        sections.push_back(std::move(s));
        return r;
    };
    const auto renumber = [&](std::string& d, auto&& symbol) {
        for (std::size_t at = 0; at + 24 <= d.size(); at += 24) store(d, at + 12, number(symbol(load<std::uint32_t>(d, at + 12))));
    };
    for (std::size_t i = 1; i < bs.size(); ++i) {
        if (bs[i].type == kRela) renumber(sections[i].data, [&](std::uint32_t s) { return fromBase.at(s); });
        if (bs[i].type == kGroup) sections[i].header.info = number(fromBase.at(bs[i].info));
    }
    // The relocations of one of the patch's sections, in the new object.
    const auto relocated = [&](std::size_t i) {
        std::string d(patch.file.data(i));
        const auto& of = ps.at(ps[i].info);
        const bool frames = of.name == ".eh_frame", debug = of.name.starts_with(".debug");
        for (std::size_t at = 0; at + 24 <= d.size(); at += 24) {
            const auto index = load<std::uint32_t>(d, at + 12);
            const auto& x = patch.symbols.at(index);
            auto symbol = fromPatch.at(index);
            if (x.type() == 3 && x.inSection()) {
                const auto entity = thing(d, at);
                store(d, at + 16, load<std::uint64_t>(d, at + 16) + after[x.section]);
                if (entity != index && !frames && !(debug && ps[x.section].flags & 4)) {
                    if (changedNames.contains(patch.symbols[entity].name)) symbol = fromPatch[entity];
                    else if (const auto k = inBaseFor(patch.symbols[entity])) symbol = fromBase[k];
                }
            }
            store(d, at + 12, number(symbol));
            store(d, at, load<std::uint64_t>(d, at) + after[ps[i].info]);
        }
        return d;
    };
    for (std::size_t i = 1; i < ps.size(); ++i) {
        if (ps[i].type == kRela && appended.at(ps[i].info)) {
            sections[relocationsOf(to[ps[i].info])].data += relocated(i);
            continue;
        }
        if (!to[i] || appended[i]) continue;
        auto& s = sections[to[i]];
        const auto place = [&](std::uint32_t section) {
            if (!section || !to.at(section)) throw Unknown{};
            return to[section];
        };
        if (s.header.type == kRela) {
            s.data = relocated(i);
            s.header.link = static_cast<std::uint32_t>(base.table);
            s.header.info = place(s.header.info);
        } else if (s.header.type == kGroup) {
            const auto name = patch.symbols.at(s.header.info).name;
            for (std::size_t at = 4; at + 4 <= s.data.size(); at += 4) store(s.data, at, place(load<std::uint32_t>(s.data, at)));
            // Another object, or the base, has a group of that name: the new code is not one of them.
            if (changedNames.contains(name)) store<std::uint32_t>(s.data, 0, 0);
            s.header.link = static_cast<std::uint32_t>(base.table);
            s.header.info = number(fromPatch.at(s.header.info));
        } else {
            if (s.header.link) s.header.link = place(s.header.link);
            if (s.header.info) throw Unknown{};
        }
    }
    for (const auto& j : jumps) {
        std::string x(24, '\0');
        store(x, 0, j.at + 1);
        store<std::uint32_t>(x, 8, 2);  // R_X86_64_PC32
        store(x, 12, number(j.target));
        store<std::int64_t>(x, 16, -4);
        sections[relocationsOf(j.section)].data += x;
    }

    std::string symbols, strings(1, '\0');
    for (const auto* list : {&locals, &globals})
        for (const auto& [name, s] : *list) {
            std::string x(24, '\0');
            if (!name.empty()) {
                store(x, 0, static_cast<std::uint32_t>(strings.size()));
                strings += name;
                strings += '\0';
            }
            store(x, 4, s.info);
            store(x, 5, s.other);
            store(x, 6, s.section);
            store(x, 8, s.value);
            store(x, 16, s.size);
            symbols += x;
        }
    // The strings may have been shared with the sections' names, which get a table of their own.
    const auto last = [&](const char* name) {
        NewSection s{name, {}, {}};
        s.header.type = 3;
        s.header.align = 1;
        sections.push_back(std::move(s));
        return sections.size() - 1;
    };
    const auto symbolNames = last(".strtab");
    sections[symbolNames].data = std::move(strings);
    sections[base.table].data = std::move(symbols);
    sections[base.table].header.link = static_cast<std::uint32_t>(symbolNames);
    sections[base.table].header.info = static_cast<std::uint32_t>(locals.size());
    for (std::size_t i = 1; i < bs.size(); ++i)
        if (bs[i].type == 3) sections[i].data = std::string(1, '\0');
    const auto sectionNames = last(".shstrtab");
    return objectBytes(sections, static_cast<std::uint16_t>(sectionNames), base.file.bytes);
}

}  // namespace

std::optional<std::string> patchObject(std::string object, std::string patch, std::string_view names, const QuietFunctions& quiet) {
    try {
        return merged(std::move(object), std::move(patch), names, quiet);
    } catch (const Unknown& u) {
        diag::debug("a changed function: stopped at {}:{}", u.at.file_name(), u.at.line());
    } catch (const std::out_of_range&) {
        diag::debug("a changed function: the object is not understood");
    }
    return std::nullopt;
}

namespace {

constexpr std::string_view kMagic = "kestrel-edit 1";
// Shorter compiles are not worth a second look at their result.
constexpr std::int64_t kWorthwhileMs = 300;

// For tests: also for small files.
bool always() { return platform::getEnv("KESTREL_FUNCTION_EDITS") == "always"; }

struct Step {
    std::string plugin, object, dwo, source;
    std::vector<std::string> argv;
};

// What a whole compile leaves for the next edits: its files, and what it read.
struct Kept {
    std::string source, record, depfile, output;
    bool wasted = false;                                            // the edit before was compiled twice, in vain at first
    std::vector<std::pair<std::string, platform::FileStat>> files;  // but the source
};
std::string keptPath(const Step& s) { return s.object + ".edit"; }

void put(std::string& out, std::string_view field) { out += std::format("{}\n{}\n", field.size(), field); }
std::optional<std::string_view> take(std::string_view& in) {
    const auto end = in.find('\n');
    std::size_t n = 0;
    if (end == std::string_view::npos || !number(in.substr(0, end), n) || in.size() - end - 1 <= n) return std::nullopt;
    const auto field = in.substr(end + 1, n);
    in.remove_prefix(end + n + 2);
    return field;
}

std::string joined(const std::vector<std::string>& argv) {
    std::string s;
    for (const auto& a : argv) (s += a) += '\n';
    return s;
}

std::optional<Kept> readKept(const Step& s) {
    const auto text = platform::readFile(platform::fromUtf8(keptPath(s)));
    if (!text) return std::nullopt;
    std::string_view in = *text;
    const auto magic = take(in), command = take(in), source = take(in), record = take(in), depfile = take(in), output = take(in), wasted = take(in), files = take(in);
    if (!files || *magic != kMagic || *command != joined(s.argv)) return std::nullopt;
    Kept k{std::string(*source), std::string(*record), std::string(*depfile), std::string(*output), *wasted == "1", {}};
    for (const auto line : split(*files, '\n')) {
        const auto a = line.find(' '), b = line.find(' ', a + 1);
        platform::FileStat st;
        if (b == std::string_view::npos || !number(line.substr(0, a), st.size) || !number(line.substr(a + 1, b - a - 1), st.mtimeNs)) return std::nullopt;
        k.files.emplace_back(line.substr(b + 1), st);
    }
    return k;
}

void forget(const Step& s) {
    std::error_code ec;
    for (const char* end : {".edit", ".base", ".base.dwo", ".patch", ".patch.txt"}) fs::remove(platform::fromUtf8(s.object + end), ec);
}

diag::Result<platform::ProcessResult> compile(const std::vector<std::string>& argv) {
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(argv.front());
    spec.args.assign(argv.begin() + 1, argv.end());
    spec.captureOutput = true;
    return platform::runProcess(spec);
}

enum class Outcome : std::uint8_t {
    Done,    // the object has the edited functions
    Whole,   // compile the source
    Wasted,  // the same, after the functions were compiled in vain
    Error,   // they do not compile
};

// Whether the messages of the functions alone are all among those that the source gives anyway.
bool nothingNew(std::string_view messages, std::string_view known) {
    std::unordered_set<std::string_view> lines;
    for (const auto l : split(known, '\n')) lines.insert(l);
    return std::ranges::all_of(split(messages, '\n'), [&](std::string_view l) { return lines.contains(l) || l.ends_with(" generated."); });
}

Outcome patched(const Step& s, const std::optional<Kept>& kept) {
    if (!kept) return Outcome::Whole;
    for (const auto& [path, st] : kept->files) {
        const auto now = platform::statFile(platform::fromUtf8(path));
        if (!now.exists || now.size != st.size || now.mtimeNs != st.mtimeNs) return Outcome::Whole;
    }
    const auto known = readSourceFunctions(kept->record);
    const auto text = platform::readFile(platform::fromUtf8(s.source));
    if (!known || !text) return Outcome::Whole;
    const auto edit = findFunctionEdit(kept->source, *text, *known);
    const auto messages = edit ? moveMessages(kept->output, s.source, *edit) : std::nullopt;
    if (!messages || std::ranges::any_of(edit->used, [&](const std::string& w) { return kept->output.contains(w); }) || (edit->size > text->size() / 2 && !always())) return Outcome::Whole;

    const std::string base = s.object + ".base", baseDwo = s.dwo.empty() ? std::string() : base + ".dwo", patch = s.object + ".patch", names = patch + ".txt";
    std::error_code ec;
    if (!edit->functions.empty()) {
        std::vector<std::string> argv;
        for (std::size_t i = 0; i < s.argv.size(); ++i) {
            const auto& a = s.argv[i];
            if (a == "-MD" || a == "-gsplit-dwarf") continue;
            if (a == "-MF") ++i;
            else argv.push_back(i && s.argv[i - 1] == "-o" ? patch : a);
        }
        std::string ranges;
        for (const auto& [from, to] : edit->functions) ranges += std::format("{}{}-{}", ranges.empty() ? "" : ",", from, to);
        // A warning about something that only skipped code uses says nothing.
        argv.insert(argv.end(), {"-ffunction-sections", "-fdata-sections", "-ggnu-pubnames", "-fplugin=" + s.plugin, "-fplugin-arg-kestrel_edit-record=" + names,
                                 "-fplugin-arg-kestrel_edit-parse=" + ranges, "-Wno-unused-function", "-Wno-unused-member-function", "-Wno-unused-template",
                                 "-Wno-unneeded-internal-declaration", "-Wno-unneeded-member-function", "-Wno-unused-const-variable",
                                 "-Wno-unused-private-field", "-Wno-undefined-internal", "-Wno-undefined-inline"});
        fs::remove(platform::fromUtf8(names), ec);
        const auto r = compile(argv);
        if (!r) return Outcome::Whole;
        if (r->exitCode != 0) return Outcome::Error;
        if (platform::readFile(platform::fromUtf8(s.source)).value_or("") != *text) return Outcome::Whole;  // saved again meanwhile
        if (!nothingNew(r->output, *messages)) {
            diag::debug("a changed function: the compiler has something to say: {}", r->output);
            return Outcome::Wasted;
        }
    }
    const auto here = fs::current_path(ec);
    const auto path = platform::toUtf8((here / platform::fromUtf8(s.source)).lexically_normal());
    const auto moved = moveLines(base, baseDwo, platform::toUtf8(here), {{path, &edit->lines}});
    if (!moved) return Outcome::Wasted;
    std::string object, dwo;
    for (const auto& [file, bytes] : *moved) (file == base ? object : dwo) = bytes;
    const auto orBase = [](std::string& bytes, const std::string& file) {
        if (!bytes.empty()) return true;
        auto read = platform::readFile(platform::fromUtf8(file));
        if (read) bytes = std::move(*read);
        return read.has_value();
    };
    if (!orBase(object, base) || (!s.dwo.empty() && !orBase(dwo, baseDwo))) return Outcome::Wasted;
    if (!edit->functions.empty()) {
        auto code = platform::readFile(platform::fromUtf8(patch));
        const auto said = platform::readFile(platform::fromUtf8(names));
        if (!code || !said) return Outcome::Wasted;
        auto all = patchObject(std::move(object), std::move(*code), *said, known->quiet);
        if (!all) return Outcome::Wasted;
        object = std::move(*all);
    }
    // The object last: it says that all is done.
    if ((!s.dwo.empty() && !platform::atomicWriteUnflushed(platform::fromUtf8(s.dwo), dwo)) ||
        !platform::atomicWriteUnflushed(platform::fromUtf8(s.object + ".d"), kept->depfile) ||
        !platform::atomicWriteUnflushed(platform::fromUtf8(s.object), object))
        return Outcome::Wasted;
    if (!messages->empty()) diag::write(diag::Stream::Out, *messages);
    return Outcome::Done;
}

// After a whole compile: keeps what the next edit needs.
void keep(const Step& s, const std::string& source, const std::string& output, bool wasted, std::int64_t startedNs) {
    const auto record = platform::readFile(platform::fromUtf8(s.object + ".patch.txt")), depfile = platform::readFile(platform::fromUtf8(s.object + ".d"));
    const auto now = platform::readFile(platform::fromUtf8(s.source));
    if (!record || !depfile || !now || *now != source || !readSourceFunctions(*record)) return;
    std::string files;
    for (const auto& path : cache::parseDepfile(*depfile)) {
        if (fp::normalizePath(path) == fp::normalizePath(s.source)) continue;
        const auto st = platform::statFile(platform::fromUtf8(path));
        if (!st.exists || st.mtimeNs >= startedNs) return;
        files += std::format("{} {} {}\n", st.size, st.mtimeNs, path);
    }
    const auto st = platform::statFile(platform::fromUtf8(s.plugin));
    files += std::format("{} {} {}\n", st.size, st.mtimeNs, s.plugin);
    std::error_code ec;
    fs::copy_file(platform::fromUtf8(s.object), platform::fromUtf8(s.object + ".base"), ec);
    if (!ec && !s.dwo.empty()) fs::copy_file(platform::fromUtf8(s.dwo), platform::fromUtf8(s.object + ".base.dwo"), ec);
    std::string text;
    for (const std::string_view field : {kMagic, std::string_view(joined(s.argv))}) put(text, field);
    for (const std::string_view field : {std::string_view(source), std::string_view(*record), std::string_view(*depfile), std::string_view(output),
                                         std::string_view(wasted ? "1" : "0"), std::string_view(files)})
        put(text, field);
    if (ec || !platform::atomicWriteUnflushed(platform::fromUtf8(keptPath(s)), text)) forget(s);
}

}  // namespace

int runEditStep(const std::vector<std::string>& args) {
    Step s;
    std::size_t i = 0;
    for (; i + 1 < args.size() && args[i] != "--"; i += 2)
        (args[i] == "--plugin" ? s.plugin : args[i] == "--out" ? s.object : args[i] == "--dwo" ? s.dwo : s.source) = args[i + 1];
    if (i < args.size()) s.argv.assign(args.begin() + static_cast<std::ptrdiff_t>(i) + 1, args.end());
    if (s.argv.empty() || s.plugin.empty() || s.object.empty() || s.source.empty()) {
        diag::warn("__edit: no command given");
        return 2;
    }
    const auto kept = readKept(s);
    const auto outcome = patched(s, kept);
    const bool wasted = outcome == Outcome::Wasted;
    if (outcome == Outcome::Done) return 0;
    if (outcome == Outcome::Error) {
        // The messages of the whole source are the right ones. What is kept stays good for the next edit.
        auto argv = s.argv;
        argv.emplace_back("-fsyntax-only");
        if (const auto r = compile(argv); r && r->exitCode != 0) {
            diag::write(diag::Stream::Out, r->output);
            return r->exitCode;
        }
    }
    forget(s);

    // Only for a source that is being edited, not for all that read a changed header.
    const auto source = platform::statFile(platform::fromUtf8(s.source)), object = platform::statFile(platform::fromUtf8(s.object));
    auto argv = s.argv;
    std::string text;
    const bool edited = !(wasted && kept->wasted) && source.exists && object.exists && source.mtimeNs > object.mtimeNs;
    if (edited) {
        if (auto t = platform::readFile(platform::fromUtf8(s.source))) text = std::move(*t);
        argv.insert(argv.end(), {"-fplugin=" + s.plugin, "-fplugin-arg-kestrel_edit-record=" + s.object + ".patch.txt"});
    }
    const auto started = std::chrono::steady_clock::now();
    // Files that change from now on may not be what the compiler reads.
    const auto startedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto r = compile(argv);
    if (!r) {
        diag::warn("{}", r.error().message);
        return 1;
    }
    if (!r->output.empty()) diag::write(diag::Stream::Out, r->output);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (edited && r->exitCode == 0 && (took >= kWorthwhileMs || always())) keep(s, text, r->output, wasted, startedNs);
    std::error_code ec;
    fs::remove(platform::fromUtf8(s.object + ".patch.txt"), ec);
    return r->exitCode;
}

}  // namespace kestrel::exec
