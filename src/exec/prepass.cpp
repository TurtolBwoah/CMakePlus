#include "cache_step.hpp"
#include <kestrel/exec/checksums.hpp>
#include <kestrel/exec/prepass.hpp>

#include <kestrel/diag/log.hpp>
#include <kestrel/fp/hash.hpp>
#include <kestrel/fp/path.hpp>
#include <kestrel/fp/tokens.hpp>
#include <kestrel/platform/fs.hpp>
#include <kestrel/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace kestrel::exec {

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
constexpr bool kCaseInsensitive = true;
#else
constexpr bool kCaseInsensitive = false;
#endif

constexpr std::string_view kSigFile = "inputs.sig";
constexpr std::string_view kSigHeader = "kestrel-inputs 3\n";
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

// Lookup by path without building a key string per path (this runs over every
// file of the project in every build that is not a no-op).
struct PathHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept {
        if constexpr (!kCaseInsensitive) return std::hash<std::string_view>{}(s);
        std::uint64_t h = 14695981039346656037ull;  // FNV-1a
        for (char c : s) h = (h ^ static_cast<unsigned char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c)) * 1099511628211ull;
        return static_cast<std::size_t>(h);
    }
};
struct PathEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        if constexpr (!kCaseInsensitive) return a == b;
        const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        return std::ranges::equal(a, b, {}, low, low);
    }
};
template <class V>
using PathMap = std::unordered_map<std::string_view, V, PathHash, PathEq>;  // keys point into the graph or the deps
using PathSet = std::unordered_set<std::string_view, PathHash, PathEq>;

std::string_view nameOf(std::string_view p) {
    const auto slash = p.find_last_of(kCaseInsensitive ? "/\\" : "/");
    return slash == std::string_view::npos ? p : p.substr(slash + 1);
}

bool isUnder(std::string_view path, std::string_view dir) {
    return path.size() > dir.size() && path[dir.size()] == '/' && PathEq{}(path.substr(0, dir.size()), dir);
}

// Calls `f` with every line of `text` (without its newline).
template <class F>
void forEachLine(std::string_view text, F&& f) {
    while (!text.empty()) {
        const auto nl = text.find('\n');
        f(text.substr(0, nl));
        if (nl == std::string_view::npos) break;
        text.remove_prefix(nl + 1);
    }
}

// Ninja's deps log, read in place: positions of the node paths, and per node
// the ids it read. Later records win.
struct DepsLog {
    struct Node {
        std::size_t at = 0, size = 0;
    };
    struct List {
        std::size_t at = std::string::npos;  // npos: no record for this node
        std::size_t count = 0;
    };
    std::string bytes;
    std::vector<Node> nodes;
    std::vector<List> lists;  // parallel to nodes
    std::size_t end = 0;      // parsed up to here
    bool changed = false;     // the last parse() replaced a list by a different one, or added one

    [[nodiscard]] std::string_view raw(std::uint32_t i) const { return std::string_view(bytes).substr(nodes[i].at, nodes[i].size); }
    [[nodiscard]] bool has(std::uint32_t i) const { return lists[i].at != std::string::npos; }
    [[nodiscard]] std::uint32_t dep(std::uint32_t i, std::size_t k) const { return u32At(bytes, lists[i].at + 4 * k); }

    // Parses on from `end`.
    void parse() {
        const std::string_view d = bytes;
        constexpr std::string_view kSignature = "# ninjadeps\n";
        changed = false;
        if (end == 0) {
            if (!d.starts_with(kSignature) || d.size() < kSignature.size() + 4) return;
            if (u32At(d, kSignature.size()) != 4) return;
            end = kSignature.size() + 4;
        }
        while (end + 4 <= d.size()) {
            const std::uint32_t header = u32At(d, end);
            const bool isDeps = (header >> 31) != 0;
            const std::uint32_t size = header & 0x7FFFFFFFu;
            const std::size_t rec = end + 4;
            if (size > d.size() - rec || size < 4) return;  // truncated tail: Ninja recovers the same way
            if (isDeps) {
                if (size % 4 != 0 || size < 12) return;
                const std::uint32_t outId = u32At(d, rec);
                if (outId >= nodes.size()) return;
                const List list{rec + 12, (size - 12) / 4};
                for (std::size_t k = 0; k < list.count; ++k)
                    if (u32At(d, list.at + 4 * k) >= nodes.size()) return;
                List& old = lists[outId];
                if (old.at == std::string::npos || old.count != list.count ||
                    d.substr(old.at, 4 * old.count) != d.substr(list.at, 4 * list.count))
                    changed = true;
                old = list;
            } else {
                std::size_t n = size - 4;
                while (n > 0 && d[rec + n - 1] == '\0') --n;
                if (u32At(d, rec + size - 4) != ~static_cast<std::uint32_t>(nodes.size())) return;
                nodes.push_back({rec, n});
                lists.emplace_back();
            }
            end = rec + size;
        }
    }
};

// The deps log of a build folder, with absolute paths made on demand.
class Deps {
public:
    Deps() = default;
    Deps(const graph::Graph& g, std::string bytes) : root_(g.meta().root) {
        log_.bytes = std::move(bytes);
        log_.parse();
        paths_.resize(log_.nodes.size());
    }
    // Takes the log's new content. False when it does not continue the old one
    // (Ninja rewrote the log, or the old one had a damaged tail).
    bool append(std::string bytes) {
        if (log_.end == 0 || log_.end != log_.bytes.size() || !bytes.starts_with(log_.bytes)) return false;
        log_.bytes = std::move(bytes);
        log_.parse();
        paths_.resize(log_.nodes.size());
        listsChanged_ |= log_.changed;
        return true;
    }
    // Whether append() changed what any output depends on (since the last markRecorded()).
    [[nodiscard]] bool listsChanged() const { return listsChanged_; }
    void markRecorded() { listsChanged_ = false; }
    [[nodiscard]] std::uint32_t size() const { return static_cast<std::uint32_t>(log_.nodes.size()); }
    [[nodiscard]] bool has(std::uint32_t i) const { return log_.has(i); }  // is node `i` an output with a list?
    [[nodiscard]] std::size_t count(std::uint32_t i) const { return log_.lists[i].count; }
    [[nodiscard]] std::uint32_t dep(std::uint32_t i, std::size_t k) const { return log_.dep(i, k); }
    [[nodiscard]] std::string_view name(std::uint32_t i) const { return nameOf(log_.raw(i)); }
    [[nodiscard]] const std::string& path(std::uint32_t i) const {
        std::string& p = paths_[i];
        if (p.empty()) p = fp::joinPath(root_, log_.raw(i));
        return p;
    }

private:
    std::string root_;
    DepsLog log_;
    mutable std::vector<std::string> paths_;
    bool listsChanged_ = false;
};

struct LoadedDeps {
    Deps deps;
    std::string baseSig;  // sigText of the log that deps.listsChanged() compares with
    std::string sig;      // and of the log now
};

// (No std::format: this runs for every file of the project, in every build.)
std::string sigText(const platform::FileSig& s) {
    std::string out(1, s.exists ? '1' : '0');
    out.reserve(96);
    const auto num = [&](auto v) {
        char buf[24];
        out += '\t';
        out.append(buf, std::to_chars(buf, buf + sizeof buf, v).ptr);
    };
    num(s.size);
    num(s.mtimeNs);
    num(s.changeNs);
    num(s.fileId);
    return out;
}

// The deps log of `g`. Kept while the process runs: the pre-pass, the
// signature recording and the E2101 check read the same log, and after a build
// only the records it added are parsed.
LoadedDeps& loadDeps(const graph::Graph& g) {
    static std::string loadedFor;
    static LoadedDeps loaded;
    const fs::path file = platform::fromUtf8(g.meta().buildDir + "/.ninja_deps");
    const std::string sig = sigText(platform::fileSignature(file));
    const std::string id = g.meta().root + "\n" + g.meta().buildDir;
    if (id == loadedFor && sig == loaded.sig && !sig.starts_with('0')) return loaded;
    auto bytes = platform::readFile(file);
    if (!bytes) bytes.emplace();
    if (id != loadedFor || !loaded.deps.append(*bytes)) loaded = LoadedDeps{Deps(g, std::move(*bytes)), sig, {}};
    loadedFor = id;
    loaded.sig = sig;
    return loaded;
}

// The lists of the log that `keep` accepts, with the action that produces
// their output. Lists of edges that no longer exist are left out.
template <class Keep>
std::vector<std::pair<std::uint32_t, graph::ActionId>> depLists(const graph::Graph& g, const Deps& deps, Keep&& keep) {
    PathMap<std::uint32_t> outs;
    for (std::uint32_t i = 0; i < deps.size(); ++i)
        if (deps.has(i) && keep(i)) outs.emplace(deps.path(i), i);
    std::vector<std::pair<std::uint32_t, graph::ActionId>> lists;
    if (outs.empty()) return lists;
    lists.reserve(outs.size());
    for (const auto& a : g.artifacts())
        if (a.producer.valid())
            if (const auto it = outs.find(a.path); it != outs.end()) lists.emplace_back(it->second, a.producer);
    std::ranges::sort(lists);
    return lists;
}

// The same for the lists of the given actions.
std::vector<std::pair<std::uint32_t, graph::ActionId>> depListsOf(const graph::Graph& g, const Deps& deps,
                                                                  const std::vector<graph::ActionId>& actions) {
    std::vector<bool> wanted(g.actions().size());
    PathSet names;
    for (auto a : actions) {
        if (a.v >= wanted.size()) continue;
        wanted[a.v] = true;
        for (auto o : g.action(a).outputs) names.insert(nameOf(g.artifact(o).path));
    }
    auto lists = depLists(g, deps, [&](std::uint32_t i) { return names.contains(deps.name(i)); });
    std::erase_if(lists, [&](const auto& l) { return !wanted[l.second.v]; });
    return lists;
}

struct Input {
    std::string path;
    std::vector<graph::ActionId> readers;
};
using Inputs = std::unordered_map<std::string, Input>;  // by key(path)

// Every input file of the graph with the actions that read it: declared
// source inputs plus the discovered dependencies of each action's outputs.
// `only`, when given: just these files.
Inputs collectInputs(const graph::Graph& g, const Deps& deps, const PathSet* only = nullptr) {
    Inputs inputs;
    PathSet names;
    if (only)
        for (auto p : *only) names.insert(nameOf(p));
    static Input none;
    auto slot = [&](Input*& s, std::string_view name, auto&& path) {
        if (s) return s;
        s = &none;
        // A precompiled header that another one adds to is a step's output, which Ninja looks
        // at; refreshStalePchs() may write it again.
        if (name == "kestrel_pch.hxx.gch") return s;
        if (only && (!names.contains(name) || !only->contains(path()))) return s;
        Input& in = inputs[key(path())];
        if (in.path.empty()) in.path = path();
        return s = &in;
    };
    auto add = [](Input* s, graph::ActionId a) {
        if (s != &none && (s->readers.empty() || s->readers.back() != a)) s->readers.push_back(a);
    };
    std::vector<Input*> byArtifact(g.artifacts().size()), byNode(deps.size());
    const auto actions = g.actions();
    for (std::uint32_t i = 0; i < actions.size(); ++i)
        for (const auto* list : {&actions[i].inputs, &actions[i].implicitInputs})
            for (auto in : *list) {
                const auto& art = g.artifact(in);
                if (art.kind == graph::ArtifactKind::Source)
                    add(slot(byArtifact[in.v], nameOf(art.path), [&]() -> const std::string& { return art.path; }), graph::ActionId{i});
            }
    auto node = [&](std::uint32_t d) { return slot(byNode[d], deps.name(d), [&]() -> const std::string& { return deps.path(d); }); };
    const auto lists = depLists(g, deps, [&](std::uint32_t i) {
        if (!only) return true;
        for (std::size_t k = 0; k < deps.count(i); ++k)
            if (node(deps.dep(i, k)) != &none) return true;
        return false;
    });
    for (const auto& [i, action] : lists)
        for (std::size_t k = 0; k < deps.count(i); ++k) add(node(deps.dep(i, k)), action);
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
std::optional<SigFile> readSigFile(const std::string& buildDir) {
    auto text = platform::readFile(platform::fromUtf8(buildDir) / kSigFile);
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
    for (const auto& [node, action] : depLists(g, deps, [](std::uint32_t) { return true; })) {
        if (g.action(action).kind != graph::ActionKind::Compile) continue;
        if (only && !(*only)[action.v]) continue;
        const auto chain = searchChain(g, g.action(action), absMemo);
        for (std::size_t d = 0; d < deps.count(node); ++d) {
            const std::string& h = deps.path(deps.dep(node, d));
            // The include may have been found through any folder that holds the
            // header: with src/ and src/inc/ both searched, src/inc/a.h is
            // "inc/a.h" or "a.h".
            bool nested = false;
            for (std::size_t k = 0; k < chain.size(); ++k) {
                if (!isUnder(h, chain[k])) continue;
                const std::string r = h.substr(chain[k].size() + 1);
                for (std::size_t i = 0; i < k; ++i) {
                    Shadow sh{"", chain[i] + "/" + r, action};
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

// What the recorded signatures were made from, besides the files they list:
// the graph and Ninja's dependency lists. While neither changed, recording
// after a build only touches what that build read.
std::string originLine(const graph::Graph& g, const std::string& depsSig) {
    return "N\t" + g.contentHash().hex() + "\t" + depsSig;
}

// ---- pre-compile cutoff (Doc 19 P3)
//
// tokens.sig keeps, per C/C++ source or header of the project, the token-
// position hash and signature it had when its readers were last built
// ("T"), and the files whose later edits only touched comments ("O": real
// mtime, the mtime Ninja is told). The O lines are mirrored into
// .ninja_mtimes for the vendored Ninja.
constexpr std::string_view kTokensFile = "tokens.sig";
constexpr std::string_view kTokensHeader = "kestrel-tokens 1\n";

struct TokenRecord {
    std::string hash;  // hex; "-" when the lexer gave up
    bool usesTimestamp = false;
    std::string sig;   // sigText when hashed
    std::int64_t mtimeNs = 0;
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

// tokens.sig in memory: the lines as read, and the records changed since.
class TokenState {
public:
    std::map<std::string, std::pair<std::int64_t, std::int64_t>, std::less<>> overrides;  // path -> real, reported

    static TokenState load(const graph::Graph& g) {
        TokenState st;
        auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kTokensFile);
        if (!text || !std::string_view(*text).starts_with(kTokensHeader)) return st;
        st.text_ = std::move(*text);
        bool sorted = true;
        forEachLine(std::string_view(st.text_).substr(kTokensHeader.size()), [&](std::string_view line) {
            if (line.starts_with("T\t")) {
                const auto t1 = line.find('\t', 2);
                const auto t2 = t1 == std::string_view::npos ? t1 : line.find('\t', t1 + 1);
                if (t2 == std::string_view::npos) return;
                const auto path = line.substr(2, t1 - 2);
                sorted &= st.lines_.empty() || st.lines_.back().first < path;
                st.lines_.emplace_back(path, line);
                st.usesTimestamp_ |= line.substr(t2).starts_with("\t1\t");
            } else if (line.starts_with("O\t")) {
                const auto f = splitTabs(line);
                if (f.size() != 4) return;
                std::int64_t real = 0, reported = 0;
                std::from_chars(f[2].data(), f[2].data() + f[2].size(), real);
                std::from_chars(f[3].data(), f[3].data() + f[3].size(), reported);
                st.overrides[std::string(f[1])] = {real, reported};
            }
        });
        if (!sorted) return {};  // not what store() writes
        return st;
    }

    // Whether any file used __TIMESTAMP__ when the state was loaded.
    [[nodiscard]] bool usesTimestamp() const { return usesTimestamp_; }

    [[nodiscard]] std::optional<TokenRecord> find(std::string_view path) const {
        if (const auto e = edits_.find(path); e != edits_.end()) return e->second;
        const auto it = std::ranges::lower_bound(lines_, path, {}, &std::pair<std::string_view, std::string_view>::first);
        if (it == lines_.end() || it->first != path) return std::nullopt;
        const auto f = splitTabs(it->second);
        if (f.size() != 9) return std::nullopt;
        TokenRecord r{std::string(f[2]), f[3] == "1", std::string(it->second.substr(static_cast<std::size_t>(f[4].data() - it->second.data()))), 0};
        std::from_chars(f[6].data(), f[6].data() + f[6].size(), r.mtimeNs);
        return r;
    }
    void set(const std::string& path, TokenRecord r) {
        edits_[path] = std::move(r);
        overrides.erase(path);
    }
    // Forgets a file; false when nothing was known about it.
    bool erase(const std::string& path) {
        const bool had = find(path).has_value();
        if (had) edits_[path] = std::nullopt;
        return overrides.erase(path) != 0 || had;
    }
    template <class Keep>
    void retain(Keep&& keep) {
        for (const auto& [path, line] : lines_)
            if (!keep(path)) edits_[std::string(path)] = std::nullopt;
        std::erase_if(overrides, [&](const auto& o) { return !keep(o.first); });
    }

    [[nodiscard]] Result<void> store(const graph::Graph& g) const {
        std::string out(kTokensHeader), mtimes;
        out.reserve(text_.size() + 256 * edits_.size());
        const auto put = [&](const auto& e) {
            if (e.second) out += std::format("T\t{}\t{}\t{}\t{}\n", e.first, e.second->hash, e.second->usesTimestamp ? 1 : 0, e.second->sig);
        };
        auto e = edits_.begin();
        for (const auto& [path, line] : lines_) {
            for (; e != edits_.end() && e->first < path; ++e) put(*e);
            if (e != edits_.end() && e->first == path) {
                put(*e++);
                continue;
            }
            out += line;
            out += '\n';
        }
        for (; e != edits_.end(); ++e) put(*e);
        for (const auto& [p, o] : overrides) {
            out += std::format("O\t{}\t{}\t{}\n", p, o.first, o.second);
            // Ninja knows a file by the path in build.ninja or the depfile:
            // relative to the root for project files; list the absolute one too.
            const auto real = ninjaTimestamp(o.first), seen = ninjaTimestamp(o.second);
            mtimes += std::format("{}\t{}\t{}\n", real, seen, fp::relativeTo(p, g.meta().root, kCaseInsensitive));
            mtimes += std::format("{}\t{}\t{}\n", real, seen, p);
        }
        const auto dir = platform::fromUtf8(g.meta().buildDir);
        if (auto w = platform::writeIfChanged(dir / ".ninja_mtimes", mtimes); !w) return std::unexpected(w.error());
        if (out == text_) return {};
        return platform::atomicWriteUnflushed(dir / kTokensFile, out);
    }

private:
    std::string text_;
    std::vector<std::pair<std::string_view, std::string_view>> lines_;  // path, line; sorted, views into text_
    std::map<std::string, std::optional<TokenRecord>, std::less<>> edits_;  // nullopt: removed
    bool usesTimestamp_ = false;
};

// MSVC and clang-cl options that put the checksums elsewhere (/Zi: a shared
// PDB, /GL: code for the linker), hash the object (/Brepro) or write other
// paths into it.
bool hidesChecksums(std::string_view x) {
    return x.starts_with("/Zi") || x.starts_with("/ZI") || x == "/GL" || x.starts_with("-flto") || x == "/Brepro" || x.starts_with("/ZH:") ||
           x.contains("pathmap") || x.contains("prefix-map") || x.contains("trimfile") || x.contains("deterministic");
}

// Whether comment-only edits may skip compiles at all in this build, and if
// so whether the checksums in debug info have to follow (checksums.hpp).
enum class Cutoff : std::uint8_t { Off, On, OnWithChecksums };
Cutoff cutoffMode(const graph::Graph& g) {
    const bool coff = g.meta().family == toolchain::Family::Msvc || g.meta().family == toolchain::Family::ClangCl;
    Cutoff mode = Cutoff::On;
    if (auto v = platform::getEnv("KESTREL_TOKEN_CUTOFF"); v && *v == "0") return Cutoff::Off;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile && a.kind != graph::ActionKind::Pch) continue;
        bool debugInfo = false, checksums = true;
        for (const auto& x : a.argv) {
            if (x.size() < 2 || (x[0] != '-' && x[0] != '/')) continue;
            // Comments kept in the output, or preprocessing tricks the lexer does not model.
            if (x == "-C" || x == "-CC" || x == "-fdirectives-only" || x == "-trigraphs" || x == "/C") return Cutoff::Off;
            // The source text itself in debug info, and Clang's coverage map,
            // which lists the regions that comments cover.
            if (x == "-gembed-source" || x == "-fcoverage-mapping") return Cutoff::Off;
            // Clang and MSVC put a checksum of every source file into debug
            // info (DWARF 5 MD5, CodeView): a comment edit changes the object.
            // -gsrc-hash=none leaves it out (toolchain/gcc, Clang 21 and later).
            if (x.starts_with("-gsrc-hash=")) checksums = x != "-gsrc-hash=none";
            else if (x.starts_with("-g") || x.starts_with("/Z7") || x.starts_with("/Zi") || x.starts_with("/ZI")) debugInfo = true;
        }
        if (g.meta().family == toolchain::Family::Gcc || !debugInfo || !checksums) continue;
        // (Without [cache], only precompiled standard headers are cached: they read no file that is edited here.)
        if (!coff || (a.cache != graph::ActionCache::None && g.meta().ownCache) || std::ranges::any_of(a.argv, hidesChecksums)) return Cutoff::Off;
        mode = Cutoff::OnWithChecksums;
    }
    return mode;
}

// A project C/C++ source or header...
bool cutoffPath(const graph::Graph& g, std::string_view path) {
    if (!isUnder(path, g.meta().root) || isUnder(path, g.meta().buildDir)) return false;
    const std::string_view name = nameOf(path);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos) return false;
    static const PathSet kExt{".c", ".cc", ".cpp", ".cxx", ".c++", ".h", ".hh", ".hpp",
                              ".hxx", ".h++", ".inl", ".ipp", ".tpp", ".ixx", ".cppm", ".ccm", ".cxxm", ".c++m", ".mpp", ".mxx"};
    return kExt.contains(name.substr(dot));
}

// ... that only compiles and precompiled headers read.
bool cutoffCandidate(const graph::Graph& g, const Input& in) {
    if (!cutoffPath(g, in.path)) return false;
    // GCC's module interfaces hold line numbers, and Clang's the sources
    // themselves, so that importers do not read a changed one.
    // shortcut: with MSVC and clang-cl before 21, interfaces and importers' objects also hold the source's
    // checksum; teach updateChecksums both when comment edits in interfaces need to be faster there.
    const auto keepsLines = [&](const graph::Action& act) {
        return !graph::exportsModule(act) || g.meta().family == toolchain::Family::Gcc ||
               (std::ranges::contains(act.argv, "-fmodules-embed-all-files") &&
                (g.meta().family == toolchain::Family::Clang || std::ranges::contains(act.argv, "-gsrc-hash=none")));
    };
    return !in.readers.empty() && std::ranges::all_of(in.readers, [&](graph::ActionId a) {
        const auto& act = g.action(a);
        if (act.kind == graph::ActionKind::Pch) return true;
        return act.kind == graph::ActionKind::Compile && keepsLines(act) &&
               std::ranges::all_of(act.implicitOutputs, [&](graph::ArtifactId o) { return g.artifact(o).path.ends_with(".dwo"); });
    });
}

// Precompiled headers of which an input changed only in comments, by their
// first output, one per line. They are as good as before, but Clang refuses
// one when an input's size changed, and GCC then forgets the input's
// `#pragma once`: they are made again before the next compile
// (refreshStalePchs).
constexpr std::string_view kStalePchFile = "stale-pch.txt";

std::set<std::string> readStalePchs(const graph::Graph& g) {
    std::set<std::string> stale;
    if (const auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kStalePchFile))
        forEachLine(*text, [&](std::string_view line) { stale.emplace(line); });
    return stale;
}

Result<void> writeStalePchs(const graph::Graph& g, const std::set<std::string>& stale) {
    const fs::path file = platform::fromUtf8(g.meta().buildDir) / kStalePchFile;
    std::error_code ec;
    if (stale.empty()) {
        fs::remove(file, ec);
        return {};
    }
    std::string text;
    for (const auto& p : stale) text += p + "\n";
    return platform::atomicWrite(file, text);
}

}  // namespace

bool refreshStalePchs(const graph::Graph& g, const Tools& tools, const std::set<std::string>& also) {
    auto stale = readStalePchs(g);
    if (!also.empty()) {
        stale.insert(also.begin(), also.end());
        (void)writeStalePchs(g, stale);  // should this be interrupted
    }
    if (stale.empty()) return false;
    // One that adds to another comes after it: in waves.
    std::vector<std::vector<const graph::Action*>> waves;
    std::map<graph::ArtifactId, std::size_t> waveOf;
    for (auto id : g.topoOrder()) {
        const auto& a = g.action(id);
        if (a.kind != graph::ActionKind::Pch || a.outputs.empty()) continue;
        // clang-cl does not name the headers of the one it adds to.
        if (!stale.contains(g.artifact(a.outputs.front()).path) &&
            std::ranges::none_of(a.implicitInputs, [&](auto in) { return waveOf.contains(in); }))
            continue;
        std::size_t wave = 0;
        for (auto in : a.implicitInputs)
            if (const auto it = waveOf.find(in); it != waveOf.end()) wave = std::max(wave, it->second + 1);
        for (auto o : a.outputs) waveOf[o] = wave;
        waves.resize(std::max(waves.size(), wave + 1));
        waves[wave].push_back(&a);
    }
    diag::verbose("precompiling {} headers again", waveOf.size());
    for (const auto& todo : waves) platform::forEachRange(todo.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) {
            const auto& a = *todo[i];
            std::vector<std::pair<fs::path, std::int64_t>> outputs;
            bool ok = true;
            for (const auto* list : {&a.outputs, &a.implicitOutputs})
                for (auto o : *list) {
                    const auto p = platform::fromUtf8(g.artifact(o).path);
                    const auto sig = platform::fileSignature(p);
                    ok &= sig.exists;
                    outputs.emplace_back(p, sig.mtimeNs);
                }
            if (!ok) continue;  // Ninja makes it anyway
            auto spec = stepEnvironment(g);
            const auto argv = commandArgv(g, a, tools);
            spec.exe = platform::fromUtf8(argv.front());
            spec.args.assign(argv.begin() + 1, argv.end());
            spec.cwd = platform::fromUtf8(g.meta().root);
            spec.captureOutput = true;
            const auto r = platform::runProcess(spec);
            ok = r && r->exitCode == 0;
            // The mtimes it had: Ninja must not run its users.
            for (const auto& [p, mtime] : outputs) ok = ok && detail::setPchMtime(platform::toUtf8(p), mtime);
            std::error_code ec;
            if (!a.depfile.empty()) fs::remove(platform::fromUtf8(a.depfile), ec);
            // Left to Ninja, which also reports the error.
            if (!ok)
                for (const auto& [p, mtime] : outputs) fs::remove(p, ec);
        }
    }, 1);
    (void)writeStalePchs(g, {});
    return true;
}

std::int64_t ninjaTimestamp(std::int64_t mtimeNs) {
#ifdef _WIN32
    return mtimeNs / 100 + 116444736000000000LL - 126227704000000000LL;
#else
    return mtimeNs;
#endif
}

NinjaDepsLog parseNinjaDepsLog(std::string_view d) {
    DepsLog log;
    log.bytes = d;
    log.parse();
    NinjaDepsLog result;
    result.nodes.reserve(log.nodes.size());
    for (std::uint32_t i = 0; i < log.nodes.size(); ++i) {
        result.nodes.emplace_back(log.raw(i));
        if (!log.has(i)) continue;
        auto& list = result.deps[i];
        list.reserve(log.lists[i].count);
        for (std::size_t k = 0; k < log.lists[i].count; ++k) list.push_back(log.dep(i, k));
    }
    result.complete = log.end != 0 && log.end == d.size();
    return result;
}

std::map<std::string, std::vector<std::string>> readNinjaDeps(const std::string& file) {
    auto bytes = platform::readFile(platform::fromUtf8(file));
    if (!bytes) return {};
    return parseNinjaDeps(*bytes);
}

std::map<std::string, std::vector<std::string>> parseNinjaDeps(std::string_view d) {
    const NinjaDepsLog log = parseNinjaDepsLog(d);
    std::map<std::string, std::vector<std::string>> result;
    for (const auto& [out, ids] : log.deps) {
        std::vector<std::string> list;
        list.reserve(ids.size());
        for (auto i : ids) list.push_back(log.nodes[i]);
        result[log.nodes[out]] = std::move(list);
    }
    return result;
}

namespace {

// Writes the signature file again with some of its lines replaced (by the
// position of the old line; an empty text drops it).
Result<void> rewriteSignatures(const graph::Graph& g, const SigFile& recorded,
                               const std::unordered_map<const char*, std::string>& edits) {
    std::string out;
    out.reserve(recorded.text.size() + 128 * edits.size());
    forEachLine(recorded.text, [&](std::string_view line) {
        const auto e = edits.find(line.data());
        if (e != edits.end() && e->second.empty()) return;
        out += e == edits.end() ? line : std::string_view(e->second);
        out += '\n';
    });
    return platform::atomicWriteUnflushed(platform::fromUtf8(g.meta().buildDir) / kSigFile, out);
}

// "F\t<path>\t<signature>" and "D\t..." lines.
struct SigLine {
    std::string_view line, path, sig;
};
std::optional<SigLine> parseSigLine(std::string_view line) {
    if (!line.starts_with("F\t") && !line.starts_with("D\t")) return std::nullopt;
    const auto t = line.find('\t', 2);
    if (t == std::string_view::npos) return std::nullopt;
    return SigLine{line, line.substr(2, t - 2), line.substr(t + 1)};
}

// The names in a folder, or nullopt when it cannot be listed.
std::optional<std::set<std::string>> listNames(const std::string& dir) {
    std::error_code ec;
    std::set<std::string> names;
    for (fs::directory_iterator it(platform::fromUtf8(dir), ec), end; !ec && it != end; it.increment(ec))
        names.insert(key(platform::toUtf8(it->path().filename())));
    if (ec) return std::nullopt;
    return names;
}

}  // namespace

struct InputScan {
    std::optional<SigFile> recorded;
    std::string_view origin;             // its N line
    std::vector<SigLine> lines;          // its F and D lines
    std::vector<platform::FileSig> sigs;  // parallel to lines: the files now
    std::vector<char> differs;            // not vector<bool>: written from several threads
};

std::shared_ptr<const InputScan> scanInputs(const std::string& buildDir) {
    const auto scan = std::make_shared<InputScan>();
    scan->recorded = readSigFile(buildDir);
    if (!scan->recorded) return scan;
    auto& lines = scan->lines;
    forEachLine(scan->recorded->lines, [&](std::string_view line) {
        if (auto l = parseSigLine(line)) lines.push_back(*l);
        else if (line.starts_with("N\t")) scan->origin = line;
    });
    // Stat every recorded file and directory. Doc 19 P10: on several threads
    // (the kernel serves them in parallel; large trees spend most of a no-op
    // build here).
    scan->sigs.resize(lines.size());
    scan->differs.resize(lines.size());
    platform::forEachRange(lines.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) {
            scan->sigs[i] = platform::fileSignature(platform::fromUtf8(lines[i].path));
            scan->differs[i] = sigText(scan->sigs[i]) != lines[i].sig;
        }
    });
    return scan;
}

Result<PrepassStats> invalidateChangedInputs(const graph::Graph& g, const std::function<void()>& onChange,
                                             std::shared_ptr<const InputScan> scan) {
    PrepassStats st;
    if (!scan) scan = scanInputs(g.meta().buildDir);
    const auto& [recorded, origin, lines, sigs, differs] = *scan;
    if (!recorded) return st;  // first build: Ninja decides
    st.haveSignatures = true;
    PathSet changedFiles;
    std::map<std::string_view, std::size_t> changedDirs;  // -> index of its line
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!differs[i]) continue;
        if (lines[i].line[0] == 'F') changedFiles.insert(lines[i].path);
        else changedDirs.emplace(lines[i].path, i);
    }
    if (changedFiles.empty() && changedDirs.empty()) return st;
    // Also for what turns out to be a new comment: that costs a Ninja that is
    // stopped again, while waiting for the answer costs every other edit more.
    if (onChange && !changedFiles.empty()) onChange();

    Inputs inputs;
    if (!changedFiles.empty()) {
        const Deps& deps = loadDeps(g).deps;
        inputs = collectInputs(g, deps, &changedFiles);
    }
    std::set<std::uint32_t> dirty;
    std::unordered_map<const char*, std::string> restamped;  // old line -> new line
    TokenState tokens;
    if (!changedFiles.empty()) tokens = TokenState::load(g);
    std::optional<Cutoff> cutoff;
    bool tokensChanged = false;
    // Files of which only comments or whitespace changed, no token moved: the
    // readers' outputs stay as they are (Doc 19 P3). With the mtime they had.
    std::map<std::size_t, std::int64_t> commentsOnly;
    std::set<std::string> stalePchs;
    const bool pchChecksInputs = g.meta().family != toolchain::Family::Msvc;
    std::vector<ChecksumEdit> checksumEdits;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!differs[i] || lines[i].line[0] != 'F' || lines[i].sig.starts_with(kRacy) || !sigs[i].exists) continue;
        const auto it = inputs.find(key(lines[i].path));
        if (it == inputs.end() || !cutoffCandidate(g, it->second)) continue;
        const auto rec = tokens.find(it->second.path);
        if (!rec || rec->hash == "-" || rec->usesTimestamp) continue;
        const auto content = platform::readFile(platform::fromUtf8(it->second.path));
        const auto th = content ? fp::tokenPositionHash(*content) : std::nullopt;
        if (!th || th->usesTimestamp || th->hash.hex() != rec->hash) continue;
        // Last: it looks at every command, and most edits do not get here.
        if (!cutoff) cutoff = tokens.usesTimestamp() ? Cutoff::Off : cutoffMode(g);
        if (*cutoff == Cutoff::Off) break;
        commentsOnly.emplace(i, rec->mtimeNs);
        checksumEdits.push_back({it->second.path, it->second.readers});
    }
    if (!commentsOnly.empty() && *cutoff == Cutoff::OnWithChecksums && !updateChecksums(g, checksumEdits)) commentsOnly.clear();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!differs[i] || lines[i].line[0] != 'F') continue;
        const auto it = inputs.find(key(lines[i].path));
        if (it == inputs.end()) continue;
        const Input& in = it->second;
        const auto& now = sigs[i];
        const std::string& path = in.path;
        const bool racy = lines[i].sig.starts_with(kRacy);
        if (const auto c = commentsOnly.find(i); c != commentsOnly.end()) {
            diag::debug("pre-pass: {} changed only in comments", path);
            tokens.overrides[path] = {now.mtimeNs, c->second};
            restamped[lines[i].line.data()] = std::format("F\t{}\t{}", lines[i].path, sigText(now));
            tokensChanged = true;
            ++st.cutoff;
            if (pchChecksInputs)
                for (auto a : in.readers)
                    if (const auto& act = g.action(a); act.kind == graph::ActionKind::Pch && !act.outputs.empty())
                        stalePchs.insert(g.artifact(act.outputs.front()).path);
            continue;
        }
        // Ninja may now run readers with this content: until a successful
        // build records it again, no reader is known to match the record.
        if (tokens.erase(path)) tokensChanged = true;
        ++st.changed;
        st.changedFiles.push_back(path);
        diag::debug("pre-pass: {} changed", path);
        for (auto a : in.readers) {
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
    }
    if (!changedDirs.empty()) {
        // Whether the recorded candidates still are what a new recording would
        // find. If not, the folders keep their old line and the next recording
        // starts over.
        bool stale = false;
        PathMap<graph::ActionId> compileByOutput;
        auto shadowed = [&](std::string_view candidate, std::string_view output) {
            if (!platform::statFile(platform::fromUtf8(candidate)).exists) return;
            stale = true;
            if (compileByOutput.empty())
                for (const auto& a : g.artifacts())
                    if (a.producer.valid()) compileByOutput.emplace(a.path, a.producer);
            const auto it = compileByOutput.find(output);
            if (it == compileByOutput.end()) return;
            ++st.changed;
            diag::debug("pre-pass: {} now shadows an included header", candidate);
            dirty.insert(it->second.v);
        };
        if (const auto shadows = readShadowFile(g, *recorded)) {
            // Folders change often (editors save by renaming), and thousands
            // of candidates can share one: list it once instead of a stat each.
            std::map<std::string_view, std::optional<std::set<std::string>>> names;
            for (const auto& [dir, i] : changedDirs) stale |= !(names[dir] = listNames(std::string(dir)));
            std::string_view lastDir;
            const std::optional<std::set<std::string>>* listed = nullptr;
            forEachLine(*shadows, [&](std::string_view line) {
                const auto t1 = line.find('\t', 2);  // C watched-dir candidate action-output
                if (!line.starts_with("C\t") || t1 == std::string_view::npos) return;
                if (const auto dir = line.substr(2, t1 - 2); dir != lastDir || !listed) {
                    lastDir = dir;
                    const auto it = names.find(dir);
                    listed = it == names.end() ? nullptr : &it->second;
                    if (!listed) return;
                }
                const auto t2 = line.find('\t', t1 + 1);
                if (t2 == std::string_view::npos) return;
                const std::string_view candidate = line.substr(t1 + 1, t2 - t1 - 1);
                if (*listed && candidate.size() > lastDir.size() + 1) {
                    const auto below = candidate.substr(lastDir.size() + 1);
                    const auto slash = below.find('/');
                    if (!(*listed)->contains(key(below.substr(0, slash)))) return;
                    if (slash != std::string_view::npos) stale = true;  // a nearer folder to watch exists now
                }
                shadowed(candidate, line.substr(t2 + 1));
            });
        } else {
            stale = true;
            for (const auto& sh : shadowCandidates(g, loadDeps(g).deps, false))
                if (const auto& a = g.action(sh.action); !a.outputs.empty()) shadowed(sh.candidate, g.artifact(a.outputs.front()).path);
        }
        if (!stale)
            for (const auto& [dir, i] : changedDirs) restamped[lines[i].line.data()] = std::format("D\t{}\t{}", dir, sigText(sigs[i]));
        else if (!origin.empty()) restamped[origin.data()] = "";
    }
    if (!stalePchs.empty()) {
        // Before the new signatures: a build stopped in between looks again.
        stalePchs.merge(readStalePchs(g));
        if (auto w = writeStalePchs(g, stalePchs); !w) return std::unexpected(w.error());
    }
    std::error_code ec;
    for (auto a : dirty)
        for (auto out : g.action(graph::ActionId{a}).outputs)
            if (fs::remove(platform::fromUtf8(g.artifact(out).path), ec)) ++st.invalidated;
    if (tokensChanged)
        if (auto w = tokens.store(g); !w) return std::unexpected(w.error());
    if (!restamped.empty()) {
        // Record the new signatures so the next build does not look again.
        if (auto w = rewriteSignatures(g, *recorded, restamped); !w) return std::unexpected(w.error());
        if (st.cutoff) diag::verbose("pre-pass: {} files changed only in comments; their readers are up to date", st.cutoff);
    }
    if (st.changed)
        diag::verbose("pre-pass: {} changed inputs; removed {} outputs", st.changed, st.invalidated);
    return st;
}

namespace {

constexpr std::string_view kUpToDateFile = "uptodate.sig";

// Everything provenUpToDate compares, minus the requested outputs. `previous`
// and `ran`, when given: the note of the build before and the actions that ran
// since; the lines of other outputs are taken from it without a stat. (Should
// such an output have changed anyway, the note does not hold and Ninja looks.)
std::string upToDateState(const graph::Graph& g, std::string_view previous = {},
                          const std::vector<graph::ActionId>* ran = nullptr) {
    const std::string& bd = g.meta().buildDir;
    const std::string graphLine = "kestrel-uptodate 1\nG\t" + g.contentHash().hex() + "\n";
    std::string s = graphLine;
    for (const char* f : {"build.ninja", ".ninja_log", ".ninja_deps"})
        s += std::format("N\t{}\t{}\n", f, sigText(platform::fileSignature(platform::fromUtf8(bd) / f)));
    std::vector<const graph::Artifact*> outputs;
    outputs.reserve(g.artifacts().size());
    for (const auto& a : g.artifacts())
        if (a.producer.valid()) outputs.push_back(&a);
    std::vector<std::string_view> old;
    if (ran && previous.starts_with(graphLine))
        forEachLine(previous, [&](std::string_view line) {
            if (line.starts_with("O\t")) old.push_back(line);
        });
    std::vector<bool> stale(g.actions().size(), old.size() != outputs.size());
    if (ran)
        for (auto a : *ran)
            if (a.v < stale.size()) stale[a.v] = true;
    std::vector<std::string> sigs(outputs.size());
    platform::forEachRange(outputs.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            if (stale[outputs[i]->producer.v]) sigs[i] = sigText(platform::fileSignature(platform::fromUtf8(outputs[i]->path)));
    });
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        if (sigs[i].empty()) {
            s += old[i];
        } else {
            s += "O\t";
            s += outputs[i]->path;
            s += '\t';
            s += sigs[i];
        }
        s += '\n';
    }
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
    forEachLine(std::string_view(*text).substr(at + 1), [&](std::string_view line) {
        if (line.starts_with("T\t")) built.insert(line.substr(2));
    });
    if (built.contains("*")) return true;
    if (outputs.empty()) return false;
    return std::ranges::all_of(outputs, [&](const std::string& o) { return built.contains(o); });
}

std::string forgetUpToDate(const graph::Graph& g) {
    const fs::path file = platform::fromUtf8(g.meta().buildDir) / kUpToDateFile;
    auto text = platform::readFile(file);
    std::error_code ec;
    fs::remove(file, ec);
    return text ? std::move(*text) : std::string();
}

std::string upToDateNote(const graph::Graph& g, const std::vector<std::string>& outputs, std::string_view previous,
                         const std::vector<graph::ActionId>* ranActions) {
    std::string s = upToDateState(g, previous, ranActions);
    if (outputs.empty()) s += "T\t*\n";
    for (const auto& o : outputs) s += std::format("T\t{}\n", o);
    return s;
}

Result<void> recordUpToDate(const graph::Graph& g, const std::string& s) {
    return platform::atomicWriteUnflushed(platform::fromUtf8(g.meta().buildDir) / kUpToDateFile, s);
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

namespace {

// Whether an input changed while the build that started at `startStamp` ran.
// Strictly later: a file written just before the build can share the
// marker's clock tick (coarse kernel timestamps), and treating it as
// racy would rebuild its readers once more for nothing. An edit in
// that same tick after the build started is the case this misses.
bool changedDuringBuild(const graph::Graph& g, const std::string& path, const platform::FileSig& sig, std::int64_t startStamp) {
    return startStamp != 0 && sig.exists && !isUnder(path, g.meta().buildDir) && std::max(sig.mtimeNs, sig.changeNs) > startStamp;
}

std::string racyLine(const std::string& path) {
    diag::info("note: {} changed during the build; what reads it is rebuilt next time", path);
    return std::format("F\t{}\t{}\t0\t0\t0\t0", path, kRacy);
}

// The token record of an input stat'ed after a build (Doc 19 P3): hashed when
// it changed since it was, once all its readers were built from it.
// The files to read are left in `todo`, for hashTokens.
struct TokenJob {
    const std::string* path;
    std::string sig;
    std::int64_t mtimeNs;
};

void recordTokens(const graph::Graph& g, TokenState& tokens, const Input& in, const platform::FileSig& sig, bool racy,
                  const std::vector<bool>& ran, std::vector<TokenJob>& todo) {
    const std::string& p = in.path;
    if (racy || !sig.exists) {
        tokens.erase(p);
        return;
    }
    std::string now = sigText(sig);
    if (const auto rec = tokens.find(p); rec && rec->sig == now) return;
    if (const auto o = tokens.overrides.find(p); o != tokens.overrides.end() && o->second.first == sig.mtimeNs) return;
    // Every reader must have been built from this content: it ran in this
    // (successful) build, which saw no change to the file while it ran,
    // or its outputs are newer than the file's last change.
    const std::int64_t changed = std::max(sig.mtimeNs, sig.changeNs);
    const bool consistent = std::ranges::all_of(in.readers, [&](graph::ActionId r) {
        if (!ran.empty() && ran[r.v]) return true;
        return std::ranges::all_of(g.action(r).outputs, [&](graph::ArtifactId o) {
            const auto os = platform::fileSignature(platform::fromUtf8(g.artifact(o).path));
            return os.exists && os.mtimeNs > changed;
        });
    });
    if (consistent) todo.push_back({&p, std::move(now), sig.mtimeNs});
}

void hashTokens(TokenState& tokens, std::vector<TokenJob>& todo) {
    std::vector<TokenRecord> records(todo.size());
    platform::forEachRange(
        todo.size(),
        [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) {
                const auto content = platform::readFile(platform::fromUtf8(*todo[i].path));
                const auto th = content ? fp::tokenPositionHash(*content) : std::nullopt;
                records[i] = {th ? th->hash.hex() : "-", th && th->usesTimestamp, std::move(todo[i].sig), todo[i].mtimeNs};
            }
        },
        8);
    for (std::size_t i = 0; i < todo.size(); ++i) tokens.set(*todo[i].path, std::move(records[i]));
}

// The usual build after an edit: the graph and every dependency list are what
// `old` was recorded from, so only the files that the actions that ran read
// can need a new line, and the shadow candidates are the same. nullopt when
// that does not hold and everything has to be recorded.
std::optional<Result<void>> recordRanInputs(const graph::Graph& g, const LoadedDeps& loaded, const SigFile& old,
                                            std::int64_t startStamp, const std::vector<graph::ActionId>& ranActions,
                                            const std::vector<bool>& ran) {
    const Deps& deps = loaded.deps;
    if (deps.listsChanged()) return std::nullopt;
    const std::string origin = originLine(g, loaded.baseSig);
    std::string_view oldOrigin;
    std::vector<SigLine> files;
    forEachLine(old.lines, [&](std::string_view line) {
        if (line.starts_with("N\t")) oldOrigin = line;
        else if (auto l = parseSigLine(line); l && line[0] == 'F') files.push_back(*l);
    });
    if (oldOrigin != origin || !std::ranges::is_sorted(files, {}, &SigLine::path)) return std::nullopt;

    // What the actions that ran read.
    struct Read {
        const std::string* path;
        const SigLine* line = nullptr;
        platform::FileSig sig{};
    };
    std::vector<Read> reads;
    PathSet seen;
    auto add = [&](const std::string& p) {
        if (seen.insert(p).second) reads.push_back({&p});
    };
    for (auto a : ranActions)
        for (const auto* list : {&g.action(a).inputs, &g.action(a).implicitInputs})
            for (auto in : *list)
                if (const auto& art = g.artifact(in); art.kind == graph::ArtifactKind::Source) add(art.path);
    std::vector<bool> seenNode(deps.size());
    for (const auto& [i, action] : depListsOf(g, deps, ranActions))
        for (std::size_t k = 0; k < deps.count(i); ++k) {
            const auto d = deps.dep(i, k);
            if (!seenNode[d]) add(deps.path(d));
            seenNode[d] = true;
        }
    for (auto& r : reads) {
        const auto it = std::ranges::lower_bound(files, std::string_view(*r.path), {}, &SigLine::path);
        if (it == files.end() || it->path != *r.path) return std::nullopt;
        r.line = &*it;
    }
    platform::forEachRange(reads.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) reads[i].sig = platform::fileSignature(platform::fromUtf8(*reads[i].path));
    });

    // Their other readers matter only for files with a new signature or token record.
    TokenState tokens = TokenState::load(g);
    PathSet wanted;
    for (const auto& r : reads) {
        const std::string now = sigText(r.sig);
        bool look = now != r.line->sig || changedDuringBuild(g, *r.path, r.sig, startStamp);
        if (!look && r.sig.exists && cutoffPath(g, *r.path)) {
            const auto rec = tokens.find(*r.path);
            const auto o = tokens.overrides.find(*r.path);
            look = (!rec || rec->sig != now) && (o == tokens.overrides.end() || o->second.first != r.sig.mtimeNs);
        }
        if (look) wanted.insert(*r.path);
    }
    std::unordered_map<const char*, std::string> edits;
    std::vector<TokenJob> todo;
    const Inputs inputs = wanted.empty() ? Inputs{} : collectInputs(g, deps, &wanted);
    for (const auto& r : reads) {
        if (!wanted.contains(*r.path)) continue;
        const auto it = inputs.find(key(*r.path));
        if (it == inputs.end()) return std::nullopt;
        const bool racy = changedDuringBuild(g, *r.path, r.sig, startStamp);
        const std::string now = sigText(r.sig);
        if (racy) {
            edits[r.line->line.data()] = racyLine(*r.path);
        } else if (now != r.line->sig) {
            // Some readers did not run (a partial build): the old line makes
            // them rebuild next time.
            if (!std::ranges::all_of(it->second.readers, [&](graph::ActionId a) { return ran[a.v]; })) continue;
            edits[r.line->line.data()] = std::format("F\t{}\t{}", *r.path, now);
        }
        if (cutoffCandidate(g, it->second)) recordTokens(g, tokens, it->second, r.sig, racy, ran, todo);
    }
    hashTokens(tokens, todo);
    edits[oldOrigin.data()] = originLine(g, loaded.sig);
    if (auto w = rewriteSignatures(g, old, edits); !w) return w;
    return tokens.store(g);
}

}  // namespace

Result<bool> recordInputSignatures(const graph::Graph& g, std::int64_t startStamp,
                                   const std::vector<graph::ActionId>* ranActions) {
    LoadedDeps& loaded = loadDeps(g);
    const Deps& deps = loaded.deps;
    const auto recorded = [&] {
        loaded.baseSig = loaded.sig;
        loaded.deps.markRecorded();
    };
    // With the set of actions that ran: an input none of whose readers ran is
    // unchanged since the last record (a changed input reruns its readers,
    // through Ninja or the pre-pass), so its line is kept without a stat; an
    // input some readers did not run (a partial build) keeps its old line if
    // it changed, so those readers still rebuild next time.
    std::vector<bool> ran;
    PathMap<std::string_view> previous;  // path -> its F line
    const auto old = readSigFile(g.meta().buildDir);
    std::optional<std::string> oldShadows;  // C lines
    if (ranActions) {
        ran.assign(g.actions().size(), false);
        for (auto a : *ranActions)
            if (a.v < ran.size()) ran[a.v] = true;
        if (old) {
            if (auto done = recordRanInputs(g, loaded, *old, startStamp, *ranActions, ran)) {
                if (!*done) return std::unexpected(done->error());
                recorded();
                return true;
            }
            oldShadows = readShadowFile(g, *old);
            forEachLine(old->lines, [&](std::string_view line) {
                if (const auto l = parseSigLine(line); l && line[0] == 'F') previous.emplace(l->path, line);
            });
        }
    }
    const auto inputs = collectInputs(g, deps);
    std::vector<const Input*> entries;
    entries.reserve(inputs.size());
    for (const auto& [k, v] : inputs) entries.push_back(&v);
    std::ranges::sort(entries, [](const Input* a, const Input* b) { return a->path < b->path; });
    std::string out(kSigHeader);
    // Doc 19 P3: inputs stat'ed now, for the token records.
    struct Fresh {
        const Input* entry;
        platform::FileSig sig;
        bool racy;
    };
    std::vector<Fresh> fresh;
    for (const auto* e : entries) {
        const std::string& p = e->path;
        const auto prev = previous.find(p);
        bool anyRan = !ranActions, allRan = !ranActions;
        if (ranActions) {
            allRan = true;
            for (auto a : e->readers) {
                if (ran[a.v]) anyRan = true;
                else allRan = false;
            }
        }
        if (!anyRan && prev != previous.end()) {
            out += prev->second;
            out += '\n';
            continue;
        }
        const auto sig = platform::fileSignature(platform::fromUtf8(p));
        const bool racy = changedDuringBuild(g, p, sig, startStamp);
        const std::string line = racy ? racyLine(p) : std::format("F\t{}\t{}", p, sigText(sig));
        if (!racy && !allRan && prev != previous.end() && prev->second != line) {
            out += prev->second;
            out += '\n';
            continue;
        }
        fresh.push_back(Fresh{e, sig, racy});
        out += line;
        out += '\n';
    }
    // With the set of actions that ran, only their shadow candidates are
    // recomputed (their dependencies may have changed); the other compiles'
    // C lines are kept.
    std::vector<std::string_view> keptShadows;
    if (oldShadows) {
        PathMap<graph::ActionId> byFirstOutput;
        const auto actions = g.actions();
        for (std::uint32_t i = 0; i < actions.size(); ++i)
            if (!actions[i].outputs.empty())
                byFirstOutput.emplace(g.artifact(actions[i].outputs.front()).path, graph::ActionId{i});
        forEachLine(*oldShadows, [&](std::string_view line) {
            const auto last = line.rfind('\t');
            if (last == std::string_view::npos) return;
            const auto it = byFirstOutput.find(line.substr(last + 1));
            if (it == byFirstOutput.end() || ran[it->second.v]) return;
            keptShadows.push_back(line);
        });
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
        if (auto w = platform::atomicWriteUnflushed(dir / kShadowFile, shadowText); !w) return std::unexpected(w.error());
    out += originLine(g, loaded.sig) + "\n";
    out += std::format("S\t{}\n", shadowHash);
    if (auto w = platform::atomicWriteUnflushed(dir / kSigFile, out); !w) return std::unexpected(w.error());
    recorded();

    // Token records (Doc 19 P3) of the project sources and headers.
    TokenState tokens = TokenState::load(g);
    PathSet live;
    for (const auto* e : entries)
        if (cutoffCandidate(g, *e)) live.insert(e->path);
    tokens.retain([&](std::string_view p) { return live.contains(p); });
    std::vector<TokenJob> todo;
    for (const auto& f : fresh)
        if (live.contains(f.entry->path)) recordTokens(g, tokens, *f.entry, f.sig, f.racy, ran, todo);
    hashTokens(tokens, todo);
    if (auto w = tokens.store(g); !w) return std::unexpected(w.error());
    return false;
}

std::vector<UndeclaredInput> undeclaredGeneratedInputs(const graph::Graph& g, const std::vector<graph::ActionId>* only) {
    std::vector<UndeclaredInput> result;
    const Deps& deps = loadDeps(g).deps;
    PathMap<graph::ActionId> producers;  // every file of the graph; filled when a compile read a build-folder file
    PathSet planned;  // written by kestrel while planning (unity chunks, PCH wrappers)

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

    for (const auto& [node, reader] : only ? depListsOf(g, deps, *only) : depLists(g, deps, [](std::uint32_t) { return true; })) {
        for (std::size_t k = 0; k < deps.count(node); ++k) {
            const std::string& abs = deps.path(deps.dep(node, k));
            if (!isUnder(abs, g.meta().buildDir)) continue;
            if (producers.empty()) {
                for (const auto& a : g.artifacts()) producers.emplace(a.path, a.producer);
                for (const auto& [path, text] : g.meta().files) planned.insert(path);
            }
            if (planned.contains(abs)) continue;
            const auto a = producers.find(abs);
            const auto producer = a == producers.end() ? graph::ActionId{} : a->second;
            if (!producer.valid()) {
                result.push_back({deps.path(node), abs, false});
            } else if (producer != reader && !ancestorsOf(reader).contains(producer.v)) {
                result.push_back({deps.path(node), abs, true});
            }
        }
    }
    return result;
}

}  // namespace kestrel::exec
