#include <cmakeplus/exec/prepass.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <fstream>
#include <charconv>
#include <cstring>
#include <format>
#include <set>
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
constexpr std::string_view kSigHeader = "cmakeplus-inputs 2\n";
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
            const std::uint32_t checksum = u32At(rec, size - 4);
            if (~checksum != nodes.size()) break;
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

// `only`, when given, limits the work to the compiles it marks.
std::vector<Shadow> shadowCandidates(const graph::Graph& g, const Deps& deps, const std::vector<bool>* only = nullptr) {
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
            for (std::size_t k = 0; k < chain.size(); ++k) {
                const std::string prefix = chain[k] + "/";
                if (!key(h).starts_with(key(prefix))) continue;
                const std::string r = h.substr(prefix.size());
                for (std::size_t i = 0; i < k; ++i) {
                    Shadow sh{"", chain[i] + "/" + r, it->second};
                    std::string w = dirOf(sh.candidate);
                    while (!w.empty() && !dirExists(w)) w = dirOf(w);
                    if (w.empty()) continue;
                    sh.watched = std::move(w);
                    out.push_back(std::move(sh));
                }
                break;
            }
        }
    }
    return out;
}

std::string sigText(const platform::FileSig& s) {
    return std::format("{}\t{}\t{}\t{}\t{}", s.exists ? 1 : 0, s.size, s.mtimeNs, s.changeNs, s.fileId);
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
    const fs::path sigFile = platform::fromUtf8(g.meta().buildDir) / kSigFile;
    auto text = platform::readFile(sigFile);
    if (!text || !std::string_view(*text).starts_with(kSigHeader)) return st;  // first build: Ninja decides
    st.haveSignatures = true;
    // Fast path (the no-op build): stat every recorded file and directory, and
    // only when one changed load Ninja's deps log to find the actions to redo.
    {
        bool any = false;
        std::string_view rest = std::string_view(*text).substr(kSigHeader.size());
        while (!any && !rest.empty()) {
            const auto nl = rest.find('\n');
            const std::string_view line = rest.substr(0, nl);
            rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
            if (!(line.starts_with("F\t") || line.starts_with("D\t"))) continue;
            const auto t1 = line.find('\t', 2);
            if (t1 == std::string_view::npos) continue;
            const std::string path(line.substr(2, t1 - 2));
            any = sigText(platform::fileSignature(platform::fromUtf8(path))) != line.substr(t1 + 1);
        }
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
    std::set<std::string> changedDirs;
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
    std::string_view rest = std::string_view(*text).substr(kSigHeader.size());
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
        } else if (f.size() == 4 && f[0] == "C") {  // C watched-dir candidate action-output
            if (!changedDirs.contains(std::string(f[1]))) continue;
            if (!platform::statFile(platform::fromUtf8(std::string(f[2]))).exists) continue;
            auto it = compileByOutput.find(key(f[3]));
            if (it == compileByOutput.end()) continue;
            ++st.changed;
            diag::debug("pre-pass: {} now shadows an included header", f[2]);
            dirty.insert(it->second.v);
        }
    }
    std::error_code ec;
    for (auto a : dirty)
        for (auto out : g.action(graph::ActionId{a}).outputs)
            if (fs::remove(platform::fromUtf8(g.artifact(out).path), ec)) ++st.invalidated;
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
    for (const auto& a : g.artifacts())
        if (a.producer.valid()) s += std::format("O\t{}\t{}\n", a.path, sigText(platform::fileSignature(platform::fromUtf8(a.path))));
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
    std::vector<std::string> previousShadows;                // C lines
    if (ranActions) {
        ran.assign(g.actions().size(), false);
        for (auto a : *ranActions)
            if (a.v < ran.size()) ran[a.v] = true;
        if (auto text = platform::readFile(platform::fromUtf8(g.meta().buildDir) / kSigFile);
            text && std::string_view(*text).starts_with(kSigHeader)) {
            std::string_view rest = std::string_view(*text).substr(kSigHeader.size());
            while (!rest.empty()) {
                const auto nl = rest.find('\n');
                const std::string_view line = rest.substr(0, nl);
                rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
                if (line.starts_with("C\t")) {
                    previousShadows.emplace_back(line);
                    continue;
                }
                if (!line.starts_with("F\t")) continue;
                const auto t1 = line.find('\t', 2);
                if (t1 == std::string_view::npos) continue;
                previous.emplace(std::string(line.substr(2, t1 - 2)), std::string(line) + "\n");
            }
        }
    }
    std::string out(kSigHeader);
    const std::string buildPrefix = key(g.meta().buildDir + "/");
    for (const auto* e : entries) {
        const std::string* p = &e->first;
        const auto old = previous.find(*p);
        bool anyRan = !ranActions, allRan = !ranActions;
        if (ranActions) {
            allRan = true;
            for (auto a : e->second) {
                if (ran[a.v]) anyRan = true;
                else allRan = false;
            }
        }
        if (!anyRan && old != previous.end()) {
            out += old->second;
            continue;
        }
        const auto sig = platform::fileSignature(platform::fromUtf8(*p));
        // Strictly later: a file written just before the build can share the
        // marker's clock tick (coarse kernel timestamps), and treating it as
        // racy would rebuild its readers once more for nothing. An edit in
        // that same tick after the build started is the case this misses.
        const bool changedDuring = startStamp != 0 && sig.exists && !key(*p).starts_with(buildPrefix) &&
                                   std::max(sig.mtimeNs, sig.changeNs) > startStamp;
        if (!changedDuring && !allRan && old != previous.end() &&
            old->second != std::format("F\t{}\t{}\n", *p, sigText(sig))) {
            out += old->second;
            continue;
        }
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
    std::vector<std::string> keptShadows;
    if (ranActions) {
        std::unordered_map<std::string_view, graph::ActionId> byFirstOutput;
        const auto actions = g.actions();
        for (std::uint32_t i = 0; i < actions.size(); ++i)
            if (!actions[i].outputs.empty())
                byFirstOutput.emplace(g.artifact(actions[i].outputs.front()).path, graph::ActionId{i});
        for (auto& line : previousShadows) {
            const auto last = line.rfind('\t');
            if (last == std::string::npos) continue;
            const auto it = byFirstOutput.find(std::string_view(line).substr(last + 1));
            if (it == byFirstOutput.end() || ran[it->second.v]) continue;
            keptShadows.push_back(std::move(line));
        }
    }
    const auto shadows = shadowCandidates(g, deps, ranActions ? &ran : nullptr);
    std::set<std::string> dirs;
    {
        std::unordered_set<std::string_view> seenDirs;
        for (const auto& sh : shadows)
            if (seenDirs.insert(sh.watched).second) dirs.insert(sh.watched);
        for (const auto& line : keptShadows) {
            const auto t1 = line.find('\t', 2);
            if (t1 == std::string::npos) continue;
            const std::string_view w = std::string_view(line).substr(2, t1 - 2);
            if (seenDirs.insert(w).second) dirs.insert(std::string(w));
        }
    }
    for (const auto& d : dirs) out += std::format("D\t{}\t{}\n", d, sigText(platform::fileSignature(platform::fromUtf8(d))));
    // Kept lines are unique already (they were written deduplicated) and
    // belong to other compiles than the new ones.
    for (const auto& line : keptShadows) {
        out += line;
        out += '\n';
    }
    std::unordered_set<std::string> seen;
    for (const auto& sh : shadows) {
        const auto& a = g.action(sh.action);
        if (a.outputs.empty()) continue;
        std::string line = std::format("C\t{}\t{}\t{}\n", sh.watched, sh.candidate, g.artifact(a.outputs.front()).path);
        if (seen.insert(line).second) out += line;
    }
    return platform::atomicWrite(platform::fromUtf8(g.meta().buildDir) / kSigFile, out);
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
