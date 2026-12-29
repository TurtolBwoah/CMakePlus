#include <windhover/exec/checksums.hpp>

#include <windhover/diag/log.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <set>

namespace windhover::exec {

namespace {

constexpr std::size_t kSize = 32;  // SHA-256
constexpr std::size_t kFilesPerThread = 8;

// Little-endian integer of `n` bytes at `off`; 0 outside the file.
std::uint32_t rd(std::string_view d, std::size_t off, std::size_t n) {
    if (off > d.size() || n > d.size() - off) return 0;
    std::uint32_t v = 0;
    for (std::size_t i = n; i-- > 0;) v = (v << 8) | static_cast<unsigned char>(d[off + i]);
    return v;
}

std::string comparable(std::string_view path) { return fp::asciiLower(fp::normalizePath(path)); }

// The pieces of `what` that cross from one block of a PDB stream to the next
// where the two are not neighbours in the file.
void findAcrossBlocks(std::string_view d, std::string_view what, std::vector<Piece>& out) {
    constexpr std::string_view kMagic("Microsoft C/C++ MSF 7.00\r\n\x1a\x44\x53\0\0\0", 32);
    if (!d.starts_with(kMagic)) return;
    const std::size_t block = rd(d, 32, 4), dirSize = rd(d, 44, 4), mapAt = rd(d, 52, 4) * block;
    if (block < 512 || block > 65536 || dirSize > d.size()) return;
    std::string dir;
    for (std::size_t i = 0; i * block < dirSize; ++i) {
        const std::size_t at = std::size_t{rd(d, mapAt + 4 * i, 4)} * block;
        if (at + block > d.size()) return;
        dir += d.substr(at, std::min(block, dirSize - i * block));
    }
    const std::size_t streams = rd(dir, 0, 4);
    std::size_t next = 4 + 4 * streams;
    if (next > dir.size()) return;
    for (std::size_t s = 0; s < streams; ++s) {
        const std::uint32_t size = rd(dir, 4 + 4 * s, 4);
        const std::size_t blocks = size == 0xFFFFFFFFu ? 0 : (std::size_t{size} + block - 1) / block;
        if (blocks > (dir.size() - next) / 4) return;
        for (std::size_t i = 0; i + 1 < blocks; ++i) {
            const std::size_t a = std::size_t{rd(dir, next + 4 * i, 4)} * block, b = std::size_t{rd(dir, next + 4 * i + 4, 4)} * block;
            if (b == a + block || std::max(a, b) + block > d.size()) continue;
            std::string seam(d.substr(a + block - (kSize - 1), kSize - 1));
            seam += d.substr(b, kSize - 1);
            const auto hit = seam.find(what);
            if (hit == std::string::npos) continue;
            const std::size_t first = kSize - 1 - hit;
            out.push_back({a + block - first, 0, first});
            out.push_back({b, first, kSize - first});
        }
        next += 4 * blocks;
    }
}

struct Change {
    std::string from, to;  // checksums
};

// Rewrites the checksums in one file; false when it cannot be written.
bool rewrite(const std::filesystem::path& file, const std::vector<Change>& changes) {
    if (changes.empty()) return true;
    std::vector<std::pair<Piece, const Change*>> todo;
    {
        const auto bytes = platform::readFile(file);
        if (!bytes) return false;
        for (const auto& c : changes)
            for (const auto& p : findChecksum(*bytes, c.from)) todo.emplace_back(p, &c);
    }
    if (todo.empty()) return true;
    const auto mtime = platform::statFile(file).mtimeNs;
    {
        std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
        if (!f) return false;
        for (const auto& [p, c] : todo) {
            f.seekp(static_cast<std::streamoff>(p.at));
            f.write(c->to.data() + p.from, static_cast<std::streamsize>(p.size));
        }
        if (!f.flush()) return false;
    }
    return platform::setMtime(file, mtime).has_value();
}

}  // namespace

bool sourceChecksums(std::string_view d, std::string_view file, std::vector<std::string>& out) {
    const bool big = rd(d, 0, 2) == 0 && rd(d, 2, 2) == 0xFFFF && d.size() >= 56;
    if (!big && rd(d, 0, 2) != 0x8664 && rd(d, 0, 2) != 0xAA64 && rd(d, 0, 2) != 0x14C) return false;
    const std::size_t sections = big ? rd(d, 44, 4) : rd(d, 2, 2);
    const std::size_t table = big ? 56 : 20 + rd(d, 16, 2);
    if (table > d.size() || sections > (d.size() - table) / 40) return false;
    std::string_view strings;
    std::vector<std::string_view> lists;
    for (std::size_t i = 0; i < sections; ++i) {
        const std::size_t at = table + 40 * i;
        if (d.substr(at, 8) != ".debug$S") continue;
        const std::size_t size = rd(d, at + 16, 4), from = rd(d, at + 20, 4);
        if (from > d.size() || size > d.size() - from) return false;
        const std::string_view s = d.substr(from, size);
        if (rd(s, 0, 4) != 4) return false;  // CV_SIGNATURE_C13
        for (std::size_t p = 4; p + 8 <= s.size();) {
            const std::uint32_t kind = rd(s, p, 4);
            const std::size_t length = rd(s, p + 4, 4);
            if (length > s.size() - p - 8) return false;
            if (kind == 0xF3) strings = s.substr(p + 8, length);
            if (kind == 0xF4) lists.push_back(s.substr(p + 8, length));
            p += 8 + ((length + 3) & ~std::size_t{3});
        }
    }
    const std::string wanted = comparable(file);
    for (const auto list : lists)
        for (std::size_t p = 0; p + 6 <= list.size();) {
            const std::size_t name = rd(list, p, 4), size = rd(list, p + 4, 1), kind = rd(list, p + 5, 1);
            if (name >= strings.size() || size > list.size() - p - 6) return false;
            if (comparable(strings.substr(name, strings.find('\0', name) - name)) == wanted) {
                if (kind != 3 || size != kSize) return false;
                out.emplace_back(list.substr(p + 6, size));
            }
            p += (6 + size + 3) & ~std::size_t{3};
        }
    return true;
}

std::vector<Piece> findChecksum(std::string_view bytes, std::string_view what) {
    std::vector<Piece> out;
    if (what.size() != kSize) return out;
    for (auto at = bytes.find(what); at != std::string_view::npos; at = bytes.find(what, at + kSize)) out.push_back({at, 0, kSize});
    findAcrossBlocks(bytes, what, out);
    return out;
}

std::optional<std::string> patchInterface(std::string_view ifc, const std::vector<InterfaceChange>& changes) {
    constexpr std::size_t kOwn = 4, kRest = kOwn + kSize, kHashEntry = 4 + kSize + 4, kBoundaryEntry = 12;
    const auto own = [](std::string_view rest) {
        const auto h = fp::sha256(rest);
        return std::string(reinterpret_cast<const char*>(h.bytes.data()), kSize);
    };
    if (!ifc.starts_with("\x54\x51\x45\x1A") || ifc.size() < kRest || ifc.substr(kOwn, kSize) != own(ifc.substr(kRest))) return std::nullopt;

    // The tables, by name: {name, offset, entries, size of one} each.
    const std::size_t names = rd(ifc, kRest + 8, 4), toc = rd(ifc, kRest + 28, 4), count = rd(ifc, kRest + 32, 4);
    if (toc > ifc.size() || count > (ifc.size() - toc) / 16) return std::nullopt;
    const auto table = [&](std::string_view name, std::size_t entry) -> std::optional<std::string_view> {
        for (std::size_t at = toc; at < toc + 16 * count; at += 16) {
            const std::size_t text = names + rd(ifc, at, 4), from = rd(ifc, at + 4, 4), n = rd(ifc, at + 8, 4);
            if (text > ifc.size() || ifc.substr(text, name.size() + 1) != std::string(name) + '\0') continue;
            if (rd(ifc, at + 12, 4) != entry || from > ifc.size() || n > (ifc.size() - from) / entry) return std::nullopt;
            return ifc.substr(from, n * entry);
        }
        return std::nullopt;
    };
    const auto hashes = table(".msvc.trait.file-hash", kHashEntry);          // {file, SHA-256, 3}
    const auto ends = table(".msvc.trait.file-boundary", kBoundaryEntry);  // {file, 0, lines + 1}

    std::string out(ifc);
    for (const auto& c : changes)
        for (auto at = ifc.find(c.from, kRest); at != std::string_view::npos; at = ifc.find(c.from, at + kSize)) {
            if (!hashes || !ends) return std::nullopt;
            const std::size_t first = static_cast<std::size_t>(hashes->data() - ifc.data()) + 4;
            if (at < first || at >= first + hashes->size() || (at - first) % kHashEntry != 0) return std::nullopt;
            const std::uint32_t file = rd(ifc, at - 4, 4);
            bool found = false;
            for (std::size_t e = 0; e < ends->size(); e += kBoundaryEntry) {
                if (rd(*ends, e, 4) != file) continue;
                if (rd(*ends, e + 8, 4) != c.linesFrom + 1) return std::nullopt;
                const std::size_t to = static_cast<std::size_t>(ends->data() - ifc.data()) + e + 8;
                for (std::size_t i = 0; i < 4; ++i) out[to + i] = static_cast<char>((c.linesTo + 1) >> (8 * i));
                found = true;
            }
            if (!found) return std::nullopt;
            out.replace(at, kSize, c.to);
        }
    out.replace(kOwn, kSize, own(std::string_view(out).substr(kRest)));
    return out;
}

bool updateChecksums(const graph::Graph& g, const std::vector<ChecksumEdit>& edits) {
    std::vector<Change> changes;
    std::set<std::uint32_t> objects;  // artifact ids
    std::vector<std::vector<std::size_t>> editsOf(g.artifacts().size());
    const auto add = [&](const graph::Action& a, std::size_t e) {
        for (auto o : graph::exportsModule(a) ? std::vector{a.outputs.front()} : a.outputs)
            if (!g.artifact(o).path.ends_with(".pch") &&  // clang-cl's that add to another one have no object
                (objects.insert(o.v).second || editsOf[o.v].back() != e)) editsOf[o.v].push_back(e);
    };
    std::map<std::uint32_t, std::vector<std::size_t>> pchs;  // precompiled headers (.pch) -> edits
    std::map<std::uint32_t, std::vector<std::size_t>> ifcs;  // module interfaces -> edits of their source
    for (std::size_t e = 0; e < edits.size(); ++e)
        for (auto r : edits[e].readers) {
            const auto& a = g.action(r);
            add(a, e);
            if (graph::exportsModule(a)) ifcs[a.outputs.back().v].push_back(e);
            if (a.kind != graph::ActionKind::Pch) continue;
            // Its users hold the checksum too, but cl reports only the .pch for them.
            for (const auto* list : {&a.outputs, &a.implicitOutputs})
                for (auto o : *list)
                    if (g.artifact(o).path.ends_with(".pch")) pchs[o.v].push_back(e);
        }
    auto shared = pchs;
    shared.insert(ifcs.begin(), ifcs.end());
    if (!shared.empty())
        for (const auto& a : g.actions())
            for (const auto* list : {&a.inputs, &a.implicitInputs})
                for (auto in : *list)
                    if (const auto it = shared.find(in.v); it != shared.end() && a.kind == graph::ActionKind::Compile)
                        for (const auto e : it->second)
                            if (std::ranges::find(editsOf[a.outputs.front().v], e) == editsOf[a.outputs.front().v].end()) add(a, e);
    std::vector<std::string> now(edits.size());
    for (std::size_t e = 0; e < edits.size(); ++e) {
        const auto content = platform::readFile(platform::fromUtf8(edits[e].file));
        if (!content) return false;
        const auto hash = fp::sha256(*content);
        now[e].assign(reinterpret_cast<const char*>(hash.bytes.data()), kSize);
    }

    // The old checksums, from the objects.
    struct File {
        std::filesystem::path path;
        std::vector<Change> changes;
    };
    std::vector<File> objectFiles;
    for (auto o : objects) objectFiles.push_back({platform::fromUtf8(g.artifact(graph::ArtifactId{o}).path), {}});
    const std::vector<std::uint32_t> ids(objects.begin(), objects.end());
    std::atomic<bool> ok{true};
    platform::forEachRange(ids.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && ok; ++i) {
            auto& f = objectFiles[i];
            const auto bytes = platform::readFile(f.path);
            if (!bytes) {
                ok = false;
                return;
            }
            for (auto e : editsOf[ids[i]]) {
                std::vector<std::string> old;
                if (!sourceChecksums(*bytes, edits[e].file, old)) ok = false;
                for (auto& c : old)
                    if (c != now[e]) f.changes.push_back({std::move(c), now[e]});
            }
        }
    }, kFilesPerThread);
    if (!ok) return false;
    for (const auto& f : objectFiles)
        for (const auto& c : f.changes)
            if (std::ranges::none_of(changes, [&](const Change& x) { return x.from == c.from && x.to == c.to; })) changes.push_back(c);
    // Two files with the same old content and different new ones: their
    // checksums cannot be told apart in a library or a PDB.
    for (std::size_t i = 0; i < changes.size(); ++i)
        for (std::size_t j = 0; j < i; ++j)
            if (changes[i].from == changes[j].from) return false;

    // cl does not look at the headers again when it uses a precompiled header:
    // their checksums come from there. (Clang does, so there it is made anew.)
    if (g.meta().family == toolchain::Family::Msvc)
        for (const auto& [id, of] : pchs) {
            const auto file = platform::fromUtf8(g.artifact(graph::ArtifactId{id}).path);
            const auto bytes = platform::readFile(file);
            if (!bytes) return false;
            for (const auto e : of)
                if (findChecksum(*bytes, now[e]).empty() &&
                    std::ranges::none_of(changes, [&](const Change& c) { return c.to == now[e] && !findChecksum(*bytes, c.from).empty(); }))
                    return false;
            if (!rewrite(file, changes)) return false;
        }

    // An importer that is an interface itself holds the checksums as well.
    std::map<std::uint32_t, std::set<std::size_t>> inInterface;
    for (const auto& [id, of] : ifcs) {
        inInterface[id].insert(of.begin(), of.end());
        for (const auto& a : g.actions())
            if (graph::exportsModule(a) && std::ranges::contains(a.implicitInputs, graph::ArtifactId{id})) inInterface[a.outputs.back().v].insert(of.begin(), of.end());
    }
    std::vector<std::pair<std::filesystem::path, std::string>> interfaces;
    for (const auto& [id, of] : inInterface) {
        const auto file = platform::fromUtf8(g.artifact(graph::ArtifactId{id}).path);
        const auto bytes = platform::readFile(file);
        if (!bytes) return false;
        std::vector<InterfaceChange> todo;
        for (const auto e : of) {
            const auto after = platform::readFile(platform::fromUtf8(edits[e].file));
            const std::string& before = edits[e].before;
            if (!after || !before.ends_with('\n') || !after->ends_with('\n')) return false;
            const auto old = std::ranges::find(changes, now[e], &Change::to);
            // Not in any object: nothing says what to look for.
            if (old == changes.end()) {
                if (findChecksum(*bytes, now[e]).empty()) return false;
                continue;
            }
            const auto lines = [](std::string_view t) { return static_cast<std::uint32_t>(std::ranges::count(t, '\n')); };
            todo.push_back({old->from, old->to, lines(before), lines(*after)});
        }
        auto patched = patchInterface(*bytes, todo);
        if (!patched) return false;
        if (*patched != *bytes) interfaces.emplace_back(file, std::move(*patched));
    }
    for (const auto& [file, bytes] : interfaces) {
        const auto mtime = platform::statFile(file).mtimeNs;
        if (!platform::atomicWriteUnflushed(file, bytes) || !platform::setMtime(file, mtime)) return false;
    }

    if (changes.empty()) return true;

    // First what is made from the objects, so that an interrupted run finds
    // the old checksums in them again.
    std::vector<std::filesystem::path> made;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Archive && a.kind != graph::ActionKind::Link) continue;
        const auto uses = [&](const std::vector<graph::ArtifactId>& in) {
            return std::ranges::any_of(in, [&](graph::ArtifactId x) { return objects.contains(x.v); });
        };
        if (!uses(a.inputs) && !uses(a.implicitInputs)) continue;
        for (const auto* list : {&a.outputs, &a.implicitOutputs})
            for (auto o : *list)
                if (const auto& art = g.artifact(o); art.kind == graph::ArtifactKind::StaticLib || art.kind == graph::ArtifactKind::Pdb)
                    made.push_back(platform::fromUtf8(art.path));
    }
    platform::forEachRange(made.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && ok; ++i) {
            if (!platform::statFile(made[i]).exists) continue;  // not built yet
            if (!rewrite(made[i], changes)) ok = false;
        }
    }, 1);
    if (!ok) return false;
    platform::forEachRange(objectFiles.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && ok; ++i)
            if (!rewrite(objectFiles[i].path, objectFiles[i].changes)) ok = false;
    }, kFilesPerThread);
    diag::debug("checksums: {} objects, {} libraries and PDBs", objectFiles.size(), made.size());
    return ok;
}

}  // namespace windhover::exec
