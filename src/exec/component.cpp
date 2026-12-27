#include <cmakeplus/exec/component.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/deploy.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>

namespace cmakeplus::exec {

namespace {

constexpr std::string_view kDataSuffix = " DATA";

// Little-endian integer of `n` bytes at `off`; 0 outside the file.
std::uint32_t rd(std::string_view d, std::size_t off, std::size_t n) {
    if (off > d.size() || n > d.size() - off) return 0;
    std::uint32_t v = 0;
    for (std::size_t i = n; i-- > 0;) v = (v << 8) | static_cast<unsigned char>(d[off + i]);
    return v;
}

// The names in a .drectve section's /EXPORT: options.
void readExportDirectives(std::string_view text, std::set<std::string>& out) {
    std::size_t i = 0;
    while (i < text.size()) {
        std::string token;
        bool quoted = false;
        for (; i < text.size() && (quoted || (text[i] != ' ' && text[i] != '\0')); ++i) {
            if (text[i] == '"') quoted = !quoted;
            else token += text[i];
        }
        ++i;
        const std::string head = fp::asciiLower(token.substr(0, 8));
        if (head != "/export:" && head != "-export:") continue;
        std::string name = token.substr(8);
        name.resize(std::min(name.size(), name.find(',')));
        if (const auto eq = name.find('='); eq != std::string::npos) name.erase(0, eq + 1);
        out.insert(std::move(name));
    }
}

// The dynamic loader that a 64-bit ELF program names (PT_INTERP).
std::optional<std::string> elfInterpreter(const std::filesystem::path& program) {
    std::ifstream in(program, std::ios::binary);
    std::string head(4096, '\0');  // linkers put it right behind the headers
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<std::size_t>(in.gcount()));
    if (!head.starts_with("\x7f" "ELF")) return std::nullopt;
    const std::size_t table = rd(head, 0x20, 4), size = rd(head, 0x36, 2), count = rd(head, 0x38, 2);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t at = table + i * size;
        if (rd(head, at, 4) != 3) continue;
        const std::size_t from = rd(head, at + 8, 4), length = rd(head, at + 32, 4);
        if (length == 0 || from > head.size() || length > head.size() - from) return std::nullopt;
        return head.substr(from, length - 1);
    }
    return std::nullopt;
}

}  // namespace

Result<CoffSymbols> readCoffSymbols(std::string_view d) {
    auto bad = [](std::string_view why) {
        diag::Error e = diag::makeError("E4102", std::format("cannot read the symbols of an object file: {}", why));
        e.help.push_back("remove link_mode = \"component\" from this configuration, or compile the library without link-time "
                         "optimization flags");
        return std::unexpected(std::move(e));
    };
    if (d.size() < 20) return bad("it is too short");
    if (d.starts_with("BC\xC0\xDE")) return bad("it holds link-time optimization code");
    const bool anonymous = rd(d, 0, 2) == 0 && rd(d, 2, 2) == 0xFFFF;
    constexpr std::string_view kBigObj = "\xC7\xA1\xBA\xD1\xEE\xBA\xA9\x4B\xAF\x20\xFA\xF6\x6A\xA4\xDC\xB8";
    if (anonymous && (d.size() < 56 || d.substr(12, 16) != kBigObj)) return bad("it holds link-time optimization code");
    if (!anonymous && rd(d, 0, 2) != 0x8664 && rd(d, 0, 2) != 0xAA64) return bad("it is not a 64-bit COFF object");

    const std::size_t sectionCount = anonymous ? rd(d, 44, 4) : rd(d, 2, 2);
    const std::size_t symbolsAt = rd(d, anonymous ? 48 : 8, 4), symbolCount = rd(d, anonymous ? 52 : 12, 4);
    const std::size_t sectionsAt = anonymous ? 56 : 20 + rd(d, 16, 2);
    const std::size_t symbolSize = anonymous ? 20 : 18, sectionBytes = anonymous ? 4 : 2;
    if (sectionsAt > d.size() || sectionCount > (d.size() - sectionsAt) / 40) return bad("its section table is damaged");
    if (symbolsAt > d.size() || symbolCount > (d.size() - symbolsAt) / symbolSize) return bad("its symbol table is damaged");
    const std::string_view strings = d.substr(symbolsAt + symbolCount * symbolSize);

    CoffSymbols out;
    struct Section {
        bool code = false, comdat = false, skip = false, seen = false;
        bool shared = false;  // a COMDAT that other objects may define too
    };
    std::vector<Section> sections(sectionCount);
    for (std::size_t i = 0; i < sectionCount; ++i) {
        const std::size_t at = sectionsAt + i * 40;
        const std::uint32_t flags = rd(d, at + 36, 4);
        const std::string_view name = d.substr(at, 8);
        sections[i].code = (flags & 0x20000020) != 0;    // IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE
        sections[i].comdat = (flags & 0x1000) != 0;      // IMAGE_SCN_LNK_COMDAT
        sections[i].skip = (flags & 0x02000A00) != 0 ||  // discardable, or read by the linker only
                           name.starts_with(".CRT$");    // pointers to global constructors
        if (name == ".drectve") {
            const std::size_t size = rd(d, at + 16, 4), from = rd(d, at + 20, 4);
            if (from <= d.size()) readExportDirectives(d.substr(from, size), out.exported);
        }
    }
    for (std::size_t i = 0; i < symbolCount; ++i) {
        const std::size_t at = symbolsAt + i * symbolSize;
        const std::uint32_t value = rd(d, at + 8, 4);
        const std::uint32_t number = rd(d, at + 12, sectionBytes);  // 1-based; 0 undefined, negative special
        const std::uint32_t storage = rd(d, at + 14 + sectionBytes, 1), aux = rd(d, at + 15 + sectionBytes, 1);
        i += aux;
        if (number > sectionCount) continue;  // absolute and debug symbols
        if (storage == 3 && aux > 0 && number > 0 && !sections[number - 1].seen) {
            // The section symbol, which comes first: its record says who else may define the section.
            // 1: nobody. 5: it goes with another section.
            const std::uint32_t selection = rd(d, at + symbolSize + 14, 1);
            auto& s = sections[number - 1];
            s.seen = true;
            s.shared = s.comdat && selection != 0 && selection != 1 && selection != 5;
            continue;
        }
        if (storage != 2) continue;  // IMAGE_SYM_CLASS_EXTERNAL
        std::string name;
        if (rd(d, at, 4) == 0) {
            const std::size_t off = rd(d, at + 4, 4);
            if (off >= strings.size()) return bad("its string table is damaged");
            name = strings.substr(off, strings.find('\0', off) - off);
        } else {
            name = d.substr(at, 8);
            name.resize(std::min(name.size(), name.find('\0')));
        }
        if (number == 0) {
            // A size instead of a section: an uninitialized C variable.
            (value != 0 ? out.data : out.undefined).insert(std::move(name));
            continue;
        }
        const Section& s = sections[number - 1];
        if (s.skip) continue;
        if (!s.shared) (s.code ? out.functions : out.data).insert(std::move(name));
        // Deleting destructors (??_G, ??_E) are made by the compiler wherever needed.
        else if (s.code && name.starts_with("?") && name.contains("?$") && !name.starts_with("??_G") && !name.starts_with("??_E"))
            out.templates.insert(std::move(name));
    }
    return out;
}

Result<void> writeExportDefinitions(const std::string& list, const std::string& def) {
    auto text = platform::readFile(platform::fromUtf8(list));
    if (!text) return std::unexpected(text.error());
    CoffSymbols all;
    for (std::size_t pos = 0; pos < text->size();) {
        const auto nl = std::min(text->find('\n', pos), text->size());
        const std::string object = text->substr(pos, nl - pos);
        pos = nl + 1;
        auto bytes = platform::readFile(platform::fromUtf8(object));
        if (!bytes) return std::unexpected(bytes.error());
        auto symbols = readCoffSymbols(*bytes);
        if (!symbols) {
            auto e = symbols.error();
            e.withNote(std::format("while reading {}", object));
            return std::unexpected(std::move(e));
        }
        all.functions.merge(symbols->functions);
        all.templates.merge(symbols->templates);
        all.data.merge(symbols->data);
        all.exported.merge(symbols->exported);
    }
    // A DLL can export 65535 symbols. Template instances are the ones users
    // nearly always have themselves.
    if (all.functions.size() + all.data.size() + all.exported.size() + all.templates.size() <= 65535)
        all.functions.merge(all.templates);
    // shortcut: C symbols named like a .def keyword are not exported, because
    // link.exe does not find names in quotes. If one is ever needed, pass it
    // as an /EXPORT: option instead.
    static const std::set<std::string, std::less<>> kKeywords = {
        "BASE", "CONSTANT", "DATA", "EXPORTS", "HEAPSIZE", "LIBRARY", "NAME", "NONAME", "PRIVATE", "SECTIONS", "STACKSIZE", "VERSION"};
    std::string names;
    for (const auto& f : all.functions)
        if (!all.exported.contains(f) && !kKeywords.contains(f)) names += std::format("\t{}\n", f);
    for (const auto& v : all.data)
        if (!all.exported.contains(v) && !kKeywords.contains(v)) names += std::format("\t{}{}\n", v, kDataSuffix);
    // The linker writes no import library for a DLL without exports; users
    // name it on their command line all the same.
    if (names.empty() && all.exported.empty()) names = "\tcmakeplus_no_exports=_DllMainCRTStartup\n";
    if (auto w = platform::writeIfChanged(platform::fromUtf8(def), "EXPORTS\n" + names); !w) return std::unexpected(w.error());
    return {};
}

std::vector<SharedVariable> variablesUsedAcrossLibraries(const graph::Graph& g) {
    std::map<std::string, std::uint32_t> owners;  // variable -> target
    for (const auto& a : g.actions()) {
        if (a.argv.empty() || a.argv.front() != "__export-symbols") continue;
        auto def = platform::readFile(platform::fromUtf8(g.artifact(a.outputs.at(0)).path));
        if (!def) continue;
        for (std::size_t pos = 0; pos < def->size();) {
            const auto nl = std::min(def->find('\n', pos), def->size());
            const std::string_view line = std::string_view(*def).substr(pos, nl - pos);
            pos = nl + 1;
            if (line.starts_with('\t') && line.ends_with(kDataSuffix))
                owners.emplace(line.substr(1, line.size() - 1 - kDataSuffix.size()), a.target);
        }
    }
    std::vector<SharedVariable> found;
    if (owners.empty()) return found;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Link) continue;
        std::set<std::string> used;
        for (auto id : a.inputs) {
            if (g.artifact(id).kind != graph::ArtifactKind::Object) continue;
            auto bytes = platform::readFile(platform::fromUtf8(g.artifact(id).path));
            if (!bytes) continue;
            if (auto symbols = readCoffSymbols(*bytes)) used.merge(symbols->undefined);
        }
        for (const auto& u : used)
            if (const auto it = owners.find(u); it != owners.end() && it->second != a.target)
                found.push_back({g.targets()[a.target].name, g.targets()[it->second].name, u});
    }
    return found;
}

namespace {

// What the last check of the shared libraries of link_mode = "auto" saw; the file is as old as that check.
struct Checked {
    std::filesystem::path file;
    platform::FileStat stat;
    std::set<std::string, std::less<>> needs;  // symbols that libraries take from elsewhere
    bool newNeeds = false;                     // a library linked since needs others

    [[nodiscard]] bool isNew(const platform::FileStat& st) const { return st.exists && (!stat.exists || st.mtimeNs >= stat.mtimeNs); }
};

Checked lastCheck(const graph::Graph& g) {
    Checked c;
    c.file = platform::fromUtf8(g.meta().buildDir) / "component-checked.txt";
    c.stat = platform::statFile(c.file);
    if (const auto text = platform::readFile(c.file))
        for (const auto line : std::views::split(*text, '\n')) c.needs.emplace(std::string_view(line));
    const std::size_t before = c.needs.size();
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Link) continue;
        const auto& out = g.artifact(a.outputs.front());
        const auto path = platform::fromUtf8(out.path);
        if (out.kind == graph::ArtifactKind::Executable || !c.isNew(platform::statFile(path))) continue;
        std::vector<std::string> needs;
        const auto bytes = platform::readFile(path);
        if (bytes && elfInterface(*bytes, &needs)) c.needs.insert(needs.begin(), needs.end());
    }
    c.newNeeds = !c.stat.exists || c.needs.size() != before;
    return c;
}

}  // namespace

bool sharedLinksMayFail(const graph::Graph& g) { return lastCheck(g).newNeeds || !variablesUsedAcrossLibraries(g).empty(); }

bool programsFindSymbols(const graph::Graph& g, const std::vector<std::string>& outputs) {
    const Checked c = lastCheck(g);
    std::vector<std::filesystem::path> programs;
    bool all = true;
    // On Windows linkers check this.
    const bool elf = g.meta().family != toolchain::Family::Msvc && g.meta().family != toolchain::Family::ClangCl;
    for (const auto& a : g.actions()) {
        if (!elf || a.kind != graph::ActionKind::Link) continue;
        const auto& out = g.artifact(a.outputs.front());
        if (out.kind != graph::ArtifactKind::Executable) continue;
        // A relinked program may lack what a library needs; so may all, when it needs something new.
        const auto path = platform::fromUtf8(out.path);
        if (const auto st = platform::statFile(path); st.exists && (c.newNeeds || c.isNew(st))) {
            if (outputs.empty() || std::ranges::contains(outputs, out.path)) programs.push_back(path);
            else all = false;
        }
    }
    std::atomic<bool> found = true;
    platform::forEachRange(programs.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && found; ++i) {
            // As `ldd -r` does: glibc's loader then lists libraries and missing symbols, and the
            // program does not run. Other loaders would run it.
            platform::ProcessSpec spec;
            const auto loader = elfInterpreter(programs[i]);
            if (!loader || !loader->contains("/ld-linux")) {
                found = false;
                return;
            }
            spec.exe = platform::fromUtf8(*loader);
            spec.args = {platform::toUtf8(programs[i])};
            spec.env = platform::currentEnvironment();
            for (const char* v : {"LD_TRACE_LOADED_OBJECTS", "LD_WARN", "LD_BIND_NOW"}) spec.env->emplace_back(v, "1");
            spec.captureOutput = true;
            const auto r = platform::runProcess(spec);
            if (!r || r->exitCode != 0 || r->output.contains("undefined symbol: ")) {
                if (r) diag::verbose("{}:\n{}", platform::toUtf8(programs[i]), r->output);
                found = false;
            }
        }
    }, 1);
    if (found && all) {
        std::string text;
        for (const auto& s : c.needs) text += s + "\n";
        if (auto w = platform::atomicWriteUnflushed(c.file, text); !w) diag::debug("{}", w.error().message);
    }
    return found;
}

}  // namespace cmakeplus::exec
