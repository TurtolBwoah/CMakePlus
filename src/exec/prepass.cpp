#include <cmakeplus/exec/prepass.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/fp/tokens.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace cmakeplus::exec {

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
constexpr bool kCaseInsensitive = true;
#else
constexpr bool kCaseInsensitive = false;
#endif

constexpr std::string_view kSigFile = "inputs.sig";
constexpr std::string_view kSigHeader = "cmakeplus-inputs 3\n";
// The places where a new header would shadow an included one. By far the
// larger part of the record (sources x headers x include directories), so it
// has its own file, read only when a watched directory changed.
constexpr std::string_view kShadowFile = "shadows.sig";
// The signature field of an input that changed while the build ran.
constexpr std::string_view kRacy = "R";

std::uint32_t u32At(std::string_view d, std::size_t pos) {
    std::uint32_t v = 0;
    std::memcpy(&v, d.data() + pos, 4);  // little-endian hosts only (x86-64, arm64)
    return v;
}

std::string absolute(const graph::Graph& g, std::string_view p) {
    return fp::isAbsolutePath(p) ? fp::normalizePath(p) : fp::joinPath(g.meta().root, p);
}

std::string key(std::string_view p) { return kCaseInsensitive ? fp::asciiLower(p) : std::string(p); }

// Ninja's deps log: node paths, and per output node the node ids it read.
struct DepsLog {
    std::vector<std::string> nodes;
    std::map<std::uint32_t, std::vector<std::uint32_t>> deps;
};

DepsLog parseDepsLog(std::string_view d) {
    DepsLog result;
    std::vector<std::string>& nodes = result.nodes;
    constexpr std::string_view kSignature = "# ninjadeps\n";
    if (!d.starts_with(kSignature) || d.size() < kSignature.size() + 4) return result;
    if (u32At(d, kSignature.size()) != 4) return result;
    std::size_t pos = kSignature.size() + 4;
    while (pos + 4 <= d.size()) {
        const std::uint32_t header = u32At(d, pos);
        const bool isDeps = (header >> 31) != 0;
        const std::uint32_t size = header & 0x7FFFFFFFu;
        pos += 4;
        if (size > d.size() - pos || size < 4) break;  // truncated tail: Ninja recovers the same way
        const std::string_view rec = d.substr(pos, size);
        pos += size;
        if (isDeps) {
            if (size % 4 != 0 || size < 12) break;
            const std::uint32_t outId = u32At(rec, 0);
            if (outId >= nodes.size()) break;
            std::vector<std::uint32_t> list;
            list.reserve((size - 12) / 4);
            for (std::size_t off = 12; off + 4 <= size; off += 4) {
                const std::uint32_t id = u32At(rec, off);
                if (id >= nodes.size()) return result;
                list.push_back(id);
            }
            result.deps[outId] = std::move(list);  // later records win
        } else {
            std::size_t n = size - 4;
            while (n > 0 && rec[n - 1] == '\0') --n;
            const std::uint32_t id = ~u32At(rec, size - 4);
            if (id != nodes.size()) break;
            nodes.emplace_back(rec.substr(0, n));
        }
    }
    return result;
}

// The deps log with every node path made absolute once (nodes are unique,
// and one header shows up in many lists).
struct Deps {
    std::vector<std::string> nodes;  // absolute
    std::vector<std::pair<const std::string*, std::vector<const std::string*>>> entries;
    [[nodiscard]] auto begin() const { return entries.begin(); }
    [[nodiscard]] auto end() const { return entries.end(); }
    [[nodiscard]] bool empty() const { return entries.empty(); }
};

// The last result is kept while the log file is unchanged: the signature
// recording and the E2101 check after a build read the same log.
const Deps& absoluteDeps(const graph::Graph& g) {
    static std::string cachedFor;
    static platform::FileSig cachedSig;
    static Deps cached;
    const std::string file = g.meta().buildDir + "/.ninja_deps";
    const auto sig = platform::fileSignature(platform::fromUtf8(file));
    const std::string id = g.meta().root + "\n" + file;
    if (id == cachedFor && sig == cachedSig && sig.exists) return cached;
    cached = Deps{};
    if (auto bytes = platform::readFile(platform::fromUtf8(file))) {
        DepsLog log = parseDepsLog(*bytes);
        cached.nodes.reserve(log.nodes.size());
        for (const auto& n : log.nodes) cached.nodes.push_back(absolute(g, n));
        cached.entries.reserve(log.deps.size());
        for (const auto& [out, ids] : log.deps) {
            std::vector<const std::string*> list;
            list.reserve(ids.size());
            for (auto i : ids) list.push_back(&cached.nodes[i]);
            cached.entries.emplace_back(&cached.nodes[out], std::move(list));
        }
    }
    cachedFor = id;
    cachedSig = sig;
    return cached;
}

// Every input file of the graph with the actions that read it: declared
// source inputs plus the discovered dependencies of each action's outputs.
std::unordered_map<std::string, std::pair<std::string, std::vector<graph::ActionId>>> collectInputs(
    const graph::Graph& g, const Deps& deps) {
    std::unordered_map<std::string, std::pair<std::string, std::vector<graph::ActionId>>> inputs;
    auto add = [&](const std::string& path, graph::ActionId a) {
        auto& e = inputs[key(path)];
        if (e.first.empty()) e.first = path;
        if (e.second.empty() || e.second.back() != a) e.second.push_back(a);
    };
    const auto actions = g.actions();
    std::unordered_map<std::string, graph::ActionId> producerByPath;
    for (std::uint32_t i = 0; i < actions.size(); ++i) {
        const graph::ActionId id{i};
        const auto& a = actions[i];
        for (const auto* list : {&a.inputs, &a.implicitInputs})
            for (auto in : *list) {
                const auto& art = g.artifact(in);
                if (art.kind == graph::ArtifactKind::Source) add(art.path, id);
            }
        for (auto out : a.outputs) producerByPath[key(g.artifact(out).path)] = id;
    }
    for (const auto& [out, list] : deps) {
        auto it = producerByPath.find(key(*out));
        if (it == producerByPath.end()) continue;  // an edge that no longer exists
        for (const std::string* d : list) add(*d, it->second);
    }
    return inputs;
}

std::string dirOf(std::string_view p) {
    const auto slash = p.find_last_of('/');
    return slash == std::string_view::npos ? std::string() : std::string(p.substr(0, slash));
}

// The directories a compile searches for quoted includes, in order: the
// source's own directory, then -I / /I / -isystem / /external:I directories.
std::vector<std::string> searchChain(const graph::Graph& g, const graph::Action& a,
                                     std::unordered_map<std::string, std::string>& absMemo) {
    std::vector<std::string> chain;
    if (!a.inputs.empty()) chain.push_back(dirOf(g.artifact(a.inputs.front()).path));
    for (std::size_t i = 1; i < a.argv.size(); ++i) {
        std::string_view x = a.argv[i];
        std::string dir;
        if (x == "-I" || x == "-isystem" || x == "/I") {
            if (i + 1 < a.argv.size()) dir = a.argv[++i];
        } else {
            for (std::string_view prefix : {"-I", "/I", "/external:I", "-isystem"}) {
                if (x.starts_with(prefix) && x.size() > prefix.size()) {
                    dir = std::string(x.substr(prefix.size()));
                    break;
                }
            }
        }
        if (dir.empty()) continue;
        auto [it, fresh] = absMemo.try_emplace(dir);
        if (fresh) it->second = absolute(g, dir);
        chain.push_back(it->second);
    }
    return chain;
}

// A place where a new file would shadow a header a compile found later in
// its search chain (Doc 6 §6.5.1): `candidate` = earlier dir + the include's
// relative name; `watched` = its directory, or the nearest existing ancestor.
struct Shadow {
    std::string watched;
    std::string candidate;
    graph::ActionId action;
};

// The recorded input signatures, or nullopt when there are none or the file is
// damaged. The last line, "S\t<hash of shadows.sig>", also marks the end.
struct SigFile {
    std::string text;
    std::string_view lines;       // F and D lines
    std::string_view shadowHash;
};
std::optional<SigFile> readSigFile(const graph::Graph& g) {
    auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kSigFile);
    constexpr std::size_t kHex = 64, kTail = kHex + 3;  // "S\t" hash "\n"
    if (!text || !std::string_view(*text).starts_with(kSigHeader) || text->size() < kSigHeader.size() + kTail) return std::nullopt;
    const std::size_t tail = text->size() - kTail;
    if ((*text)[tail - 1] != '\n' || text->compare(tail, 2, "S\t") != 0 || text->back() != '\n') return std::nullopt;
    std::optional<SigFile> s(SigFile{std::move(*text), {}, {}});
    s->lines = std::string_view(s->text).substr(kSigHeader.size(), tail - kSigHeader.size());
    s->shadowHash = std::string_view(s->text).substr(tail + 2, kHex);
    return s;
}

// The C lines recorded together with `sig`; nullopt when the file is missing,
// damaged, or newer than `sig` (a build killed between writing the two).
std::optional<std::string> readShadowFile(const graph::Graph& g, const SigFile& sig) {
    auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kShadowFile);
    if (!text || fp::hashBytes(*text).hex() != sig.shadowHash) return std::nullopt;
    return std::move(*text);
}

// `only`, when given, limits the work to the compiles it marks. `justBuilt`:
// called after a build, so a candidate that exists did not shadow anything.
std::vector<Shadow> shadowCandidates(const graph::Graph& g, const Deps& deps, bool justBuilt,
                                     const std::vector<bool>* only = nullptr) {
    std::unordered_map<std::string, graph::ActionId> producerByPath;
    const auto actions = g.actions();
    for (std::uint32_t i = 0; i < actions.size(); ++i)
        if (actions[i].kind == graph::ActionKind::Compile)
            for (auto out : actions[i].outputs) producerByPath[key(g.artifact(out).path)] = graph::ActionId{i};
    // Many candidates share directories (every compile of a target, every
    // header of a folder): stat each directory once.
    std::unordered_map<std::string, bool> exists;
    std::unordered_map<std::string, std::string> absMemo;
    auto dirExists = [&](const std::string& d) {
        auto [it, fresh] = exists.try_emplace(d, false);
        if (fresh) it->second = platform::statFile(platform::fromUtf8(d)).exists;
        return it->second;
    };
    std::vector<Shadow> out;
    for (const auto& [o, list] : deps) {
        auto it = producerByPath.find(key(*o));
        if (it == producerByPath.end()) continue;
        if (only && !(*only)[it->second.v]) continue;
        const auto chain = searchChain(g, g.action(it->second), absMemo);
        for (const std::string* hp : list) {
            const std::string& h = *hp;
            // The include may have been found through any folder that holds the
            // header: with src/ and src/inc/ both searched, src/inc/a.h is
            // "inc/a.h" or "a.h".
            bool nested = false;
            for (std::size_t k = 0; k < chain.size(); ++k) {
                const std::string prefix = chain[k] + "/";
                if (!key(h).starts_with(key(prefix))) continue;
                const std::string r = h.substr(prefix.size());
                for (std::size_t i = 0; i < k; ++i) {
                    Shadow sh{"", chain[i] + "/" + r, it->second};
                    // (Only checked for nested folders: elsewhere it cannot exist.)
                    if (justBuilt && nested && platform::statFile(platform::fromUtf8(sh.candidate)).exists) continue;
                    std::string w = dirOf(sh.candidate);
                    while (!w.empty() && !dirExists(w)) w = dirOf(w);
                    if (w.empty()) continue;
                    sh.watched = std::move(w);
                    out.push_back(std::move(sh));
                }
                nested = true;
            }
        }
    }
    return out;
}

std::string sigText(const platform::FileSig& s) {
    return std::format("{}\t{}\t{}\t{}\t{}", s.exists ? 1 : 0, s.size, s.mtimeNs, s.changeNs, s.fileId);
}

// ---- pre-compile cutoff (Doc 19 P3)
//
// tokens.sig keeps, per C/C++ source or header of the project, the token-
// position hash and signature it had when its readers were last built
// ("T"), and the files whose later edits only touched comments ("O": real
// mtime, the mtime Ninja is told). The O lines are mirrored into
// .ninja_mtimes for the vendored Ninja.
constexpr std::string_view kTokensFile = "tokens.sig";
constexpr std::string_view kTokensHeader = "cmakeplus-tokens 1\n";

struct TokenRecord {
    std::string hash;  // hex; "-" when the lexer gave up
    bool usesTimestamp = false;
    std::string sig;   // sigText when hashed
    std::int64_t mtimeNs = 0;
};

struct TokenState {
    std::map<std::string, TokenRecord> records;                            // absolute path
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> overrides;  // path -> real, reported
};

std::vector<std::string_view> splitTabs(std::string_view line) {
    std::vector<std::string_view> f;
    std::size_t start = 0;
    while (true) {
        const auto tab = line.find('\t', start);
        f.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) break;
        start = tab + 1;
    }
    return f;
}

TokenState loadTokens(const graph::Graph& g) {
    TokenState st;
    auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kTokensFile);
    if (!text || !std::string_view(*text).starts_with(kTokensHeader)) return st;
    std::string_view rest = std::string_view(*text).substr(kTokensHeader.size());
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const auto f = splitTabs(rest.substr(0, nl));
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        if (f.size() == 9 && f[0] == "T") {
            TokenRecord r{std::string(f[2]), f[3] == "1", std::string(f[4]) + "\t" + std::string(f[5]) + "\t" +
                              std::string(f[6]) + "\t" + std::string(f[7]) + "\t" + std::string(f[8]), 0};
            std::from_chars(f[6].data(), f[6].data() + f[6].size(), r.mtimeNs);
            st.records.emplace(std::string(f[1]), std::move(r));
        } else if (f.size() == 4 && f[0] == "O") {
            std::int64_t real = 0, reported = 0;
            std::from_chars(f[2].data(), f[2].data() + f[2].size(), real);
            std::from_chars(f[3].data(), f[3].data() + f[3].size(), reported);
            st.overrides[std::string(f[1])] = {real, reported};
        }
    }
    return st;
}

Result<void> storeTokens(const graph::Graph& g, const TokenState& st) {
    std::string out(kTokensHeader), mtimes;
    for (const auto& [p, r] : st.records)
        out += std::format("T\t{}\t{}\t{}\t{}\n", p, r.hash, r.usesTimestamp ? 1 : 0, r.sig);
    // Ninja's own mtime units: Unix-epoch ns on POSIX; on Windows its FILETIME
    // count (100 ns) shifted by 400 years (disk_interface.cc TimeStampFromFileTime).
    const auto ninjaTime = [](std::int64_t ns) {
#ifdef _WIN32
        return ns / 100 + 116444736000000000LL - 126227704000000000LL;
#else
        return ns;
#endif
    };
    for (const auto& [p, o] : st.overrides) {
        out += std::format("O\t{}\t{}\t{}\n", p, o.first, o.second);
        // Ninja knows a file by the path in build.ninja or the depfile:
        // relative to the root for project files; list the absolute one too.
        const auto real = ninjaTime(o.first), seen = ninjaTime(o.second);
        mtimes += std::format("{}\t{}\t{}\n", real, seen, fp::relativeTo(p, g.meta().root, kCaseInsensitive));
        mtimes += std::format("{}\t{}\t{}\n", real, seen, p);
    }
    const auto dir = platform::fromUtf8(g.meta().buildDir);
    if (auto w = platform::writeIfChanged(dir / ".ninja_mtimes", mtimes); !w) return std::unexpected(w.error());
    return platform::writeIfChanged(dir / kTokensFile, out).transform([](auto&&...) {});
}

// Whether comment-only edits may skip compiles at all in this build.
bool cutoffEnabled(const graph::Graph& g) {
    if (auto v = platform::getEnv("CMAKEPLUS_TOKEN_CUTOFF"); v && *v == "0") return false;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile && a.kind != graph::ActionKind::Pch) continue;
        for (const auto& x : a.argv) {
            // Comments kept in the output, or preprocessing tricks the lexer does not model.
            if (x == "-C" || x == "-CC" || x == "-fdirectives-only" || x == "-trigraphs" || x == "/C") return false;
            // Clang and MSVC put a checksum of every source file into debug
            // info (DWARF 5 MD5, CodeView): a comment edit changes the object.
            if (g.meta().family != toolchain::Family::Gcc && (x.starts_with("-g") || x.starts_with("/Z7") || x.starts_with("/Zi") || x.starts_with("/ZI")))
                return false;
        }
    }
    return true;
}

// A project C/C++ source or header that only compiles read.
bool cutoffCandidate(const graph::Graph& g, const std::string& path, const std::vector<graph::ActionId>& readers) {
    const std::string k = key(path);
    if (!k.starts_with(key(g.meta().root + "/")) || k.starts_with(key(g.meta().buildDir + "/"))) return false;
    const auto dot = k.find_last_of('.');
    if (dot == std::string::npos || k.find('/', dot) != std::string::npos) return false;
    static const std::set<std::string_view> kExt{".c", ".cc", ".cpp", ".cxx", ".c++", ".h", ".hh", ".hpp",
                                                 ".hxx", ".h++", ".inl", ".ipp", ".tpp", ".ixx", ".cppm"};
    if (!kExt.contains(std::string_view(k).substr(dot))) return false;
    // Not precompiled headers or module interfaces: Clang checks their inputs' size and mtime.
    return !readers.empty() && std::ranges::all_of(readers, [&](graph::ActionId a) {
        const auto& act = g.action(a);
        return act.kind == graph::ActionKind::Compile &&
               std::ranges::all_of(act.implicitOutputs, [&](graph::ArtifactId o) { return g.artifact(o).path.ends_with(".dwo"); });
    });
}

}  // namespace

std::map<std::string, std::vector<std::string>> readNinjaDeps(const std::string& file) {
    auto bytes = platform::readFile(platform::fromUtf8(file));
    if (!bytes) return {};
    return parseNinjaDeps(*bytes);
}

std::map<std::string, std::vector<std::string>> parseNinjaDeps(std::string_view d) {
    const DepsLog log = parseDepsLog(d);
    std::map<std::string, std::vector<std::string>> result;
    for (const auto& [out, ids] : log.deps) {
        std::vector<std::string> list;
        list.reserve(ids.size());
        for (auto id : ids) list.push_back(log.nodes[id]);
        result[log.nodes[out]] = std::move(list);
    }
    return result;
}

Result<PrepassStats> invalidateChangedInputs(const graph::Graph& g) {
    PrepassStats st;
    const auto recorded = readSigFile(g);
    if (!recorded) return st;  // first build: Ninja decides
    st.haveSignatures = true;
    // Fast path (the no-op build): stat every recorded file and directory, and
    // only when one changed load Ninja's deps log to find the actions to redo.
    {
        std::vector<std::string_view> lines;
        std::string_view rest = recorded->lines;
        while (!rest.empty()) {
            const auto nl = rest.find('\n');
            const std::string_view line = rest.substr(0, nl);
            rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
            if ((line.starts_with("F\t") || line.starts_with("D\t")) && line.find('\t', 2) != std::string_view::npos)
                lines.push_back(line);
        }
        // Doc 19 P10: the stats run on several threads (the kernel serves them
        // in parallel; large trees spend most of a no-op build here).
        std::atomic<bool> any{false};
        auto scan = [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to && !any.load(std::memory_order_relaxed); ++i) {
                const auto t1 = lines[i].find('\t', 2);
                const std::string path(lines[i].substr(2, t1 - 2));
                if (sigText(platform::fileSignature(platform::fromUtf8(path))) != lines[i].substr(t1 + 1)) any = true;
            }
        };
        platform::forEachRange(lines.size(), scan);
        if (!any) return st;
    }
    const auto inputs = collectInputs(g, absoluteDeps(g));
    std::unordered_map<std::string, graph::ActionId> compileByOutput;
    {
        const auto actions = g.actions();
        for (std::uint32_t i = 0; i < actions.size(); ++i)
            for (auto out : actions[i].outputs) compileByOutput[key(g.artifact(out).path)] = graph::ActionId{i};
    }
    std::set<std::uint32_t> dirty;
    std::set<std::string, std::less<>> changedDirs;
    TokenState tokens = loadTokens(g);
    const bool cutoff = cutoffEnabled(g) &&
                        std::ranges::none_of(tokens.records, [](const auto& r) { return r.second.usesTimestamp; });
    std::map<std::string, std::string> restamped;  // path -> new F line (comment-only edits)
    bool tokensChanged = false;
    auto parseSig = [](const std::vector<std::string_view>& f, std::size_t at) {
        platform::FileSig rec;
        auto num = [](std::string_view s, auto& out) { std::from_chars(s.data(), s.data() + s.size(), out); };
        rec.exists = f[at] == "1";
        num(f[at + 1], rec.size);
        num(f[at + 2], rec.mtimeNs);
        num(f[at + 3], rec.changeNs);
        num(f[at + 4], rec.fileId);
        return rec;
    };
    std::string_view rest = recorded->lines;
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        std::vector<std::string_view> f;
        std::size_t start = 0;
        while (true) {
            const auto tab = line.find('\t', start);
            f.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
            if (tab == std::string_view::npos) break;
            start = tab + 1;
        }
        if (f.size() == 7 && f[0] == "F") {  // F path sig...
            auto it = inputs.find(key(f[1]));
            if (it == inputs.end()) continue;
            ++st.inputs;
            const auto now = platform::fileSignature(platform::fromUtf8(it->second.first));
            const bool racy = f[2] == kRacy;
            if (!racy && now == parseSig(f, 2)) continue;
            const std::string& path = it->second.first;
            if (cutoff && !racy && now.exists && cutoffCandidate(g, path, it->second.second)) {
                const auto rec = tokens.records.find(path);
                if (rec != tokens.records.end() && rec->second.hash != "-" && !rec->second.usesTimestamp) {
                    const auto content = platform::readFile(platform::fromUtf8(path));
                    const auto th = content ? fp::tokenPositionHash(*content) : std::nullopt;
                    if (th && !th->usesTimestamp && th->hash.hex() == rec->second.hash) {
                        // Only comments or whitespace changed, no token moved: the
                        // readers' outputs stay as they are (Doc 19 P3).
                        diag::debug("pre-pass: {} changed only in comments", path);
                        tokens.overrides[path] = {now.mtimeNs, rec->second.mtimeNs};
                        restamped[std::string(f[1])] = std::format("F\t{}\t{}", f[1], sigText(now));
                        tokensChanged = true;
                        ++st.cutoff;
                        continue;
                    }
                }
            }
            // Ninja may now run readers with this content: until a successful
            // build records it again, no reader is known to match the record.
            if (tokens.overrides.erase(path) + tokens.records.erase(path)) tokensChanged = true;
            ++st.changed;
            diag::debug("pre-pass: {} changed", it->second.first);
            for (auto a : it->second.second) {
                // Ninja reruns an action whose input is newer than its outputs
                // by itself (and keeps restat working); only the changes it
                // cannot see need the outputs removed.
                //
                // Outputs written after the input's change time (which, unlike
                // the mtime, cannot be set back) were built from its current
                // content: an earlier build ran them and was killed before it
                // recorded signatures. Keep those.
                bool ninjaSees = now.exists;
                bool builtSince = now.exists;
                for (auto out : g.action(a).outputs) {
                    const auto o = platform::fileSignature(platform::fromUtf8(g.artifact(out).path));
                    if (!o.exists || o.mtimeNs >= now.mtimeNs) ninjaSees = false;
                    if (!o.exists || o.mtimeNs <= std::max(now.mtimeNs, now.changeNs)) builtSince = false;
                }
                if (racy || (!ninjaSees && !builtSince)) dirty.insert(a.v);
            }
        } else if (f.size() == 7 && f[0] == "D") {  // D dir sig...
            if (platform::fileSignature(platform::fromUtf8(std::string(f[1]))) != parseSig(f, 2))
                changedDirs.insert(std::string(f[1]));
        }
    }
    if (!changedDirs.empty()) {
        auto shadowed = [&](std::string_view candidate, std::string_view output) {
            if (!platform::statFile(platform::fromUtf8(candidate)).exists) return;
            const auto it = compileByOutput.find(key(output));
            if (it == compileByOutput.end()) return;
            ++st.changed;
            diag::debug("pre-pass: {} now shadows an included header", candidate);
            dirty.insert(it->second.v);
        };
        if (const auto shadows = readShadowFile(g, *recorded)) {
            for (std::string_view left = *shadows; !left.empty();) {
                const auto nl = left.find('\n');
                const auto f = splitTabs(left.substr(0, nl));  // C watched-dir candidate action-output
                left = nl == std::string_view::npos ? std::string_view() : left.substr(nl + 1);
                if (f.size() == 4 && changedDirs.contains(f[1])) shadowed(f[2], f[3]);
            }
        } else {
            for (const auto& sh : shadowCandidates(g, absoluteDeps(g), false))
                if (const auto& a = g.action(sh.action); !a.outputs.empty()) shadowed(sh.candidate, g.artifact(a.outputs.front()).path);
        }
    }
    std::error_code ec;
    for (auto a : dirty)
        for (auto out : g.action(graph::ActionId{a}).outputs)
            if (fs::remove(platform::fromUtf8(g.artifact(out).path), ec)) ++st.invalidated;
    if (tokensChanged)
        if (auto w = storeTokens(g, tokens); !w) return std::unexpected(w.error());
    if (!restamped.empty()) {
        // Record the new signatures so the next build does not look again.
        std::string out;
        std::string_view all = recorded->text;
        while (!all.empty()) {
            const auto nl = all.find('\n');
            std::string_view line = all.substr(0, nl == std::string_view::npos ? all.size() : nl + 1);
            all.remove_prefix(line.size());
            const auto f = splitTabs(line.substr(0, line.find('\n')));
            const auto r = f.size() == 7 && f[0] == "F" ? restamped.find(std::string(f[1])) : restamped.end();
            if (r != restamped.end()) out += r->second + "\n";
            else out += line;
        }
        if (auto w = platform::atomicWrite(platform::fromUtf8(g.meta().buildDir) / kSigFile, out); !w) return std::unexpected(w.error());
        diag::verbose("pre-pass: {} files changed only in comments; their readers are up to date", st.cutoff);
    }
    if (st.changed)
        diag::verbose("pre-pass: {} changed inputs; removed {} outputs", st.changed, st.invalidated);
    return st;
}

namespace {

constexpr std::string_view kUpToDateFile = "uptodate.sig";

// Everything provenUpToDate compares, minus the requested outputs.
std::string upToDateState(const graph::Graph& g) {
    const std::string& bd = g.meta().buildDir;
    std::string s = std::format("cmakeplus-uptodate 1\nG\t{}\n", g.contentHash().hex());
    for (const char* f : {"build.ninja", ".ninja_log", ".ninja_deps"})
        s += std::format("N\t{}\t{}\n", f, sigText(platform::fileSignature(platform::fromUtf8(bd) / f)));
    const auto artifacts = std::span(g.artifacts());
    std::vector<std::string> lines(artifacts.size());
    platform::forEachRange(lines.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            if (const auto& a = artifacts[i]; a.producer.valid())
                lines[i] = std::format("O\t{}\t{}\n", a.path, sigText(platform::fileSignature(platform::fromUtf8(a.path))));
    });
    for (const auto& l : lines) s += l;
    return s;
}

}  // namespace

bool provenUpToDate(const graph::Graph& g, const PrepassStats& pre, const std::vector<std::string>& outputs) {
    if (!pre.haveSignatures || pre.changed != 0 || pre.invalidated != 0) return false;
    const auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kUpToDateFile);
    if (!text) return false;
    // "T\t<output>" lines (or "T\t*" for everything) come after the state.
    const auto at = text->find("\nT\t");
    if (at == std::string::npos || std::string_view(*text).substr(0, at + 1) != upToDateState(g)) return false;
    std::set<std::string_view> built;
    std::string_view rest = std::string_view(*text).substr(at + 1);
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const auto line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        if (line.starts_with("T\t")) built.insert(line.substr(2));
    }
    if (built.contains("*")) return true;
    if (outputs.empty()) return false;
    return std::ranges::all_of(outputs, [&](const std::string& o) { return built.contains(o); });
}

void forgetUpToDate(const graph::Graph& g) {
    std::error_code ec;
    fs::remove(platform::fromUtf8(g.meta().buildDir) / kUpToDateFile, ec);
}

Result<void> recordUpToDate(const graph::Graph& g, const std::vector<std::string>& outputs) {
    std::string s = upToDateState(g);
    if (outputs.empty()) s += "T\t*\n";
    for (const auto& o : outputs) s += std::format("T\t{}\n", o);
    return platform::atomicWrite(platform::fromUtf8(g.meta().buildDir) / kUpToDateFile, s);
}

std::int64_t buildStartStamp(const graph::Graph& g) {
    const fs::path marker = platform::fromUtf8(g.meta().buildDir) / ".build-start";
    {
        // A plain write (no fsync, unlike atomicWrite): this runs on every
        // build, the no-op build included, and only the timestamp matters.
        std::ofstream f(marker, std::ios::binary | std::ios::trunc);
        if (!(f << 'x')) return 0;
    }
    return platform::fileSignature(marker).mtimeNs;
}

Result<void> recordInputSignatures(const graph::Graph& g, std::int64_t startStamp,
                                   const std::vector<graph::ActionId>* ranActions) {
    const auto& deps = absoluteDeps(g);
    const auto inputs = collectInputs(g, deps);
    std::vector<const std::pair<std::string, std::vector<graph::ActionId>>*> entries;
    for (const auto& [k, v] : inputs) entries.push_back(&v);
    std::ranges::sort(entries, [](const auto* a, const auto* b) { return a->first < b->first; });
    // With the set of actions that ran: an input none of whose readers ran is
    // unchanged since the last record (a changed input reruns its readers,
    // through Ninja or the pre-pass), so its line is kept without a stat; an
    // input some readers did not run (a partial build) keeps its old line if
    // it changed, so those readers still rebuild next time.
    std::vector<bool> ran;
    std::unordered_map<std::string, std::string> previous;  // path -> its F line
    const auto old = readSigFile(g);
    std::optional<std::string> oldShadows;  // C lines
    if (ranActions) {
        ran.assign(g.actions().size(), false);
        for (auto a : *ranActions)
            if (a.v < ran.size()) ran[a.v] = true;
        if (old) {
            oldShadows = readShadowFile(g, *old);
            for (std::string_view rest = old->lines; !rest.empty();) {
                const auto nl = rest.find('\n');
                const std::string_view line = rest.substr(0, nl);
                rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
                if (!line.starts_with("F\t")) continue;
                const auto t1 = line.find('\t', 2);
                if (t1 == std::string_view::npos) continue;
                previous.emplace(std::string(line.substr(2, t1 - 2)), std::string(line) + "\n");
            }
        }
    }
    std::string out(kSigHeader);
    const std::string buildPrefix = key(g.meta().buildDir + "/");
    // Doc 19 P3: inputs stat'ed now, for the token records.
    struct Fresh {
        const std::pair<std::string, std::vector<graph::ActionId>>* entry;
        platform::FileSig sig;
        bool racy;
    };
    std::vector<Fresh> fresh;
    for (const auto* e : entries) {
        const std::string* p = &e->first;
        const auto prev = previous.find(*p);
        bool anyRan = !ranActions, allRan = !ranActions;
        if (ranActions) {
            allRan = true;
            for (auto a : e->second) {
                if (ran[a.v]) anyRan = true;
                else allRan = false;
            }
        }
        if (!anyRan && prev != previous.end()) {
            out += prev->second;
            continue;
        }
        const auto sig = platform::fileSignature(platform::fromUtf8(*p));
        // Strictly later: a file written just before the build can share the
        // marker's clock tick (coarse kernel timestamps), and treating it as
        // racy would rebuild its readers once more for nothing. An edit in
        // that same tick after the build started is the case this misses.
        const bool changedDuring = startStamp != 0 && sig.exists && !key(*p).starts_with(buildPrefix) &&
                                   std::max(sig.mtimeNs, sig.changeNs) > startStamp;
        if (!changedDuring && !allRan && prev != previous.end() &&
            prev->second != std::format("F\t{}\t{}\n", *p, sigText(sig))) {
            out += prev->second;
            continue;
        }
        fresh.push_back(Fresh{e, sig, changedDuring});
        if (changedDuring) {
            diag::info("note: {} changed during the build; what reads it is rebuilt next time", *p);
            out += std::format("F\t{}\t{}\t0\t0\t0\t0\n", *p, kRacy);
        } else {
            out += std::format("F\t{}\t{}\n", *p, sigText(sig));
        }
    }
    // Watched directories first, so the reader knows which changed before it
    // sees their candidates.
    // With the set of actions that ran, only their shadow candidates are
    // recomputed (their dependencies may have changed); the other compiles'
    // C lines are kept.
    std::vector<std::string_view> keptShadows;
    if (oldShadows) {
        std::unordered_map<std::string_view, graph::ActionId> byFirstOutput;
        const auto actions = g.actions();
        for (std::uint32_t i = 0; i < actions.size(); ++i)
            if (!actions[i].outputs.empty())
                byFirstOutput.emplace(g.artifact(actions[i].outputs.front()).path, graph::ActionId{i});
        for (std::string_view rest = *oldShadows; !rest.empty();) {
            const auto nl = rest.find('\n');
            const std::string_view line = rest.substr(0, nl);
            rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
            const auto last = line.rfind('\t');
            if (last == std::string_view::npos) continue;
            const auto it = byFirstOutput.find(line.substr(last + 1));
            if (it == byFirstOutput.end() || ran[it->second.v]) continue;
            keptShadows.push_back(line);
        }
    }
    const auto shadows = shadowCandidates(g, deps, true, oldShadows ? &ran : nullptr);
    std::set<std::string> dirs;
    {
        std::unordered_set<std::string_view> seenDirs;
        for (const auto& sh : shadows)
            if (seenDirs.insert(sh.watched).second) dirs.insert(sh.watched);
        for (const auto& line : keptShadows) {
            const auto t1 = line.find('\t', 2);
            if (t1 == std::string_view::npos) continue;
            const std::string_view w = line.substr(2, t1 - 2);
            if (seenDirs.insert(w).second) dirs.insert(std::string(w));
        }
    }
    for (const auto& d : dirs) out += std::format("D\t{}\t{}\n", d, sigText(platform::fileSignature(platform::fromUtf8(d))));
    // Kept lines are unique already (they were written deduplicated) and
    // belong to other compiles than the new ones.
    std::string shadowText;
    for (const auto& line : keptShadows) {
        shadowText += line;
        shadowText += '\n';
    }
    std::unordered_set<std::string> seen;
    for (const auto& sh : shadows) {
        const auto& a = g.action(sh.action);
        if (a.outputs.empty()) continue;
        std::string line = std::format("C\t{}\t{}\t{}\n", sh.watched, sh.candidate, g.artifact(a.outputs.front()).path);
        if (seen.insert(line).second) shadowText += line;
    }
    // The signatures last: until they are written, their hash shows that the
    // shadow file is not the one they were recorded with.
    const auto dir = platform::fromUtf8(g.meta().buildDir);
    const std::string shadowHash = fp::hashBytes(shadowText).hex();
    if (!oldShadows || shadowHash != old->shadowHash)
        if (auto w = platform::atomicWrite(dir / kShadowFile, shadowText); !w) return w;
    out += std::format("S\t{}\n", shadowHash);
    if (auto w = platform::atomicWrite(dir / kSigFile, out); !w) return w;

    // Token records (Doc 19 P3): hash the project sources and headers that
    // changed since they were hashed, once all their readers were built from them.
    TokenState tokens = loadTokens(g);
    std::set<std::string> live;
    for (const auto* e : entries)
        if (cutoffCandidate(g, e->first, e->second)) live.insert(e->first);
    std::erase_if(tokens.records, [&](const auto& r) { return !live.contains(r.first); });
    std::erase_if(tokens.overrides, [&](const auto& o) { return !live.contains(o.first); });
    for (const auto& f : fresh) {
        const std::string& p = f.entry->first;
        if (!live.contains(p)) continue;
        auto rec = tokens.records.find(p);
        if (f.racy || !f.sig.exists) {
            if (rec != tokens.records.end()) tokens.records.erase(rec);
            tokens.overrides.erase(p);
            continue;
        }
        const std::string now = sigText(f.sig);
        if (rec != tokens.records.end() && rec->second.sig == now) continue;
        if (auto o = tokens.overrides.find(p); o != tokens.overrides.end() && o->second.first == f.sig.mtimeNs) continue;
        // Every reader must have been built from this content: it ran in this
        // (successful) build, which saw no change to the file while it ran,
        // or its outputs are newer than the file's last change.
        const std::int64_t changed = std::max(f.sig.mtimeNs, f.sig.changeNs);
        const bool consistent = std::ranges::all_of(f.entry->second, [&](graph::ActionId r) {
            if (!ran.empty() && ran[r.v]) return true;
            return std::ranges::all_of(g.action(r).outputs, [&](graph::ArtifactId o) {
                const auto os = platform::fileSignature(platform::fromUtf8(g.artifact(o).path));
                return os.exists && os.mtimeNs > changed;
            });
        });
        if (!consistent) continue;
        const auto content = platform::readFile(platform::fromUtf8(p));
        const auto th = content ? fp::tokenPositionHash(*content) : std::nullopt;
        tokens.records[p] = TokenRecord{th ? th->hash.hex() : "-", th && th->usesTimestamp, now, f.sig.mtimeNs};
        tokens.overrides.erase(p);
    }
    return storeTokens(g, tokens);
}

std::vector<UndeclaredInput> undeclaredGeneratedInputs(const graph::Graph& g) {
    std::vector<UndeclaredInput> result;
    const auto& deps = absoluteDeps(g);
    if (deps.empty()) return result;
    const std::string buildKey = key(g.meta().buildDir + "/");
    std::unordered_map<std::string, graph::ArtifactId> byPath;
    for (std::uint32_t i = 0; i < g.artifacts().size(); ++i) byPath.emplace(key(g.artifacts()[i].path), graph::ArtifactId{i});
    std::set<std::string> planned;  // written by cmakeplus while planning (unity chunks, PCH wrappers)
    for (const auto& [path, text] : g.meta().files) planned.insert(key(path));

    // Actions an action waits for, directly or transitively (computed on demand).
    std::unordered_map<std::uint32_t, std::set<std::uint32_t>> ancestors;
    auto ancestorsOf = [&](graph::ActionId start) -> const std::set<std::uint32_t>& {
        auto [it, inserted] = ancestors.try_emplace(start.v);
        if (!inserted) return it->second;
        std::vector<graph::ActionId> work{start};
        while (!work.empty()) {
            const auto& a = g.action(work.back());
            work.pop_back();
            for (const auto* list : {&a.inputs, &a.implicitInputs, &a.orderOnly})
                for (auto in : *list) {
                    const auto p = g.producerOf(in);
                    if (p.valid() && it->second.insert(p.v).second) work.push_back(p);
                }
        }
        return it->second;
    };

    for (const auto& [out, list] : deps) {
        const auto o = byPath.find(key(*out));
        if (o == byPath.end()) continue;  // an edge that no longer exists
        const auto reader = g.producerOf(o->second);
        if (!reader.valid()) continue;
        for (const std::string* absp : list) {
            const std::string& abs = *absp;
            const std::string k = key(abs);
            if (!k.starts_with(buildKey) || planned.contains(k)) continue;
            const auto a = byPath.find(k);
            const auto producer = a == byPath.end() ? graph::ActionId{} : g.producerOf(a->second);
            if (!producer.valid()) {
                result.push_back({g.artifact(o->second).path, abs, false});
            } else if (producer != reader && !ancestorsOf(reader).contains(producer.v)) {
                result.push_back({g.artifact(o->second).path, abs, true});
            }
        }
    }
    return result;
}

}  // namespace cmakeplus::exec
