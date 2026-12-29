// Doc 19 P5: resolves a build against Windhover's own cache before Ninja starts.
// A build whose results are all cached then starts no process per step.
#include "cache_step.hpp"
#include "../../third_party/ninja/src/thin_archive.h"

#include <windhover/diag/log.hpp>
#include <windhover/exec/ahead.hpp>
#include <windhover/exec/prepass.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <semaphore>
#include <set>
#include <system_error>
#include <thread>

namespace windhover::exec {

namespace fs = std::filesystem;
using namespace detail;

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

// Lookups wait for the network, not for a core.
constexpr unsigned kRemoteThreads = 64;

struct LoggedCommand {
    std::int64_t mtime = 0;
    std::uint64_t hash = 0;
};

// .ninja_log (version 6): "start\tend\tmtime\toutput\thash" lines, later ones
// win. nullopt: a version this code does not know.
std::optional<std::unordered_map<std::string, LoggedCommand>> parseBuildLog(std::string_view text) {
    std::unordered_map<std::string, LoggedCommand> log;
    if (text.empty()) return log;
    constexpr std::string_view kSignature = "# ninja log v6\n";
    if (!text.starts_with(kSignature)) return std::nullopt;
    text.remove_prefix(kSignature.size());
    while (!text.empty()) {
        const auto nl = text.find('\n');
        if (nl == std::string_view::npos) break;
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl + 1);
        std::array<std::string_view, 5> f;
        std::size_t n = 0;
        for (; n < 4; ++n) {
            const auto tab = line.find('\t');
            if (tab == std::string_view::npos) break;
            f[n] = line.substr(0, tab);
            line.remove_prefix(tab + 1);
        }
        if (n != 4) continue;
        f[4] = line;
        LoggedCommand c;
        std::from_chars(f[2].data(), f[2].data() + f[2].size(), c.mtime);
        std::from_chars(f[4].data(), f[4].data() + f[4].size(), c.hash, 16);
        log.insert_or_assign(std::string(f[3]), c);
    }
    return log;
}

// Appends to .ninja_deps (version 4, see NinjaDepsLog).
class DepsWriter {
public:
    explicit DepsWriter(const std::vector<std::string>& nodes) {
        for (const auto& n : nodes) ids_.emplace(n, static_cast<std::uint32_t>(ids_.size()));
    }
    void add(const std::string& output, std::int64_t mtime, const std::vector<std::string>& deps) {
        std::vector<std::uint32_t> list{idOf(output), static_cast<std::uint32_t>(mtime & 0xffffffff),
                                        static_cast<std::uint32_t>(static_cast<std::uint64_t>(mtime) >> 32)};
        for (const auto& d : deps) list.push_back(idOf(d));
        put(static_cast<std::uint32_t>(list.size() * 4) | 0x80000000u);
        for (auto v : list) put(v);
    }
    [[nodiscard]] const std::string& bytes() const { return out_; }
    [[nodiscard]] std::size_t size() const { return ids_.size(); }
    // Ninja refuses longer records (kMaxRecordSize in deps_log.cc).
    static constexpr std::size_t kMaxDeps = (1u << 19) / 4 - 4;

private:
    std::uint32_t idOf(const std::string& path) {
        const auto id = static_cast<std::uint32_t>(ids_.size());
        const auto [it, fresh] = ids_.try_emplace(path, id);
        if (fresh) {
            const std::size_t padding = (4 - path.size() % 4) % 4;
            put(static_cast<std::uint32_t>(path.size() + padding + 4));
            out_ += path;
            out_.append(padding, '\0');
            put(~id);
        }
        return it->second;
    }
    void put(std::uint32_t v) {
        char b[4];
        std::memcpy(b, &v, 4);  // little-endian hosts only, as Ninja's own files
        out_.append(b, 4);
    }
    std::unordered_map<std::string, std::uint32_t> ids_;
    std::string out_;
};

// The header list Ninja would record for a compile, and what it would print.
struct Reported {
    std::vector<std::string> deps;
    std::string shown;
};
Reported reportedBy(const CachedRun& run, const std::string& depfile, const std::string& output) {
    Reported r;
    if (run.deps != CachedRun::Deps::Msvc) {
        if (run.deps == CachedRun::Deps::Gcc) r.deps = cache::parseDepfile(depfile);
        for (auto& d : r.deps) d = fp::normalizePath(d);
        r.shown = output;
    } else {
        std::error_code ec;
        const std::string here = platform::toUtf8(fs::current_path(ec));
        for (auto& d : cache::parseShowIncludes(output, run.depsPrefix, &r.shown)) {
            // As Ninja's CLParser: no compiler or Windows SDK headers.
            const std::string low = fp::asciiLower(d);
            if (low.contains("program files") || low.contains("microsoft visual studio")) continue;
            r.deps.push_back(fp::relativeTo(d, here, /*caseInsensitive=*/true));
        }
        // cl.exe names the source file first.
        const auto nl = r.shown.find('\n');
        std::string first = fp::asciiLower(std::string_view(r.shown).substr(0, nl));
        while (!first.empty() && first.back() == '\r') first.pop_back();
        if (std::ranges::any_of(std::array{".c", ".cc", ".cxx", ".cpp", ".c++"}, [&](const char* e) { return first.ends_with(e); }))
            r.shown.erase(0, nl == std::string::npos ? nl : nl + 1);
    }
    std::ranges::sort(r.deps);
    r.deps.erase(std::unique(r.deps.begin(), r.deps.end()), r.deps.end());
    return r;
}

struct WorkingFolder {
    fs::path before;
    std::error_code ec;
    explicit WorkingFolder(const fs::path& p) : before(fs::current_path(ec)) {
        if (!ec) fs::current_path(p, ec);
    }
    ~WorkingFolder() {
        std::error_code e;
        fs::current_path(before, e);
    }
    WorkingFolder(const WorkingFolder&) = delete;
    WorkingFolder& operator=(const WorkingFolder&) = delete;
};

class Phase {
public:
    Phase(const graph::Graph& g, const Tools& tools, const RestoreOptions& o, fs::path root)
        : g_(g), tools_(tools), o_(o), root_(std::move(root)), map_(rootMapFor(g.meta().cachePortable)), files_(map_.root),
          cores_(static_cast<std::ptrdiff_t>(o.jobs ? o.jobs : std::max(1u, platform::hardwareConcurrency()))) {}

    RestoreStats run() {
        if (!loadLogs() || !schedule()) return stats_;
        const auto env = stepEnvironment(g_);
        ctx_ = {env.env, env.stableAddresses};
        remote_ = g_.meta().ownCache && !g_.meta().cacheRemote.empty() && !remoteRecentlyDown(root_);
        const std::size_t n = std::min<std::size_t>(remote_ ? kRemoteThreads : platform::hardwareConcurrency(), needed_);
        std::vector<std::thread> pool;  // not jthread: libc++ 18 lacks it
        for (std::size_t t = 1; t < n; ++t) pool.emplace_back([this] { work(); });
        work();
        for (auto& t : pool) t.join();
        finish();
        return stats_;
    }

private:
    // What is known of a step once its turn has come.
    enum class State : std::uint8_t {
        Current,  // its outputs are what this build should leave
        Changed,  // the same, and (fetchOnly) they are not on the disk
        Blocked,  // Ninja will run it: nothing that needs it can be looked up
    };
    struct Step {
        bool needed = false;
        std::atomic<std::uint32_t> waitsFor{0};
        std::atomic<bool> blocked{false}, inputsChanged{false}, runs{false};
    };

    std::string rel(const std::string& path) const { return fp::relativeTo(path, g_.meta().root, kWindows); }
    const std::string& pathOf(graph::ArtifactId id) const { return g_.artifact(id).path; }

    // Ninja's view of a file: its mtime (0: missing), or the one it is told to
    // see after a comment-only edit (.ninja_mtimes).
    std::int64_t mtimeOf(const std::string& path) {
        const auto st = platform::statFile(platform::fromUtf8(path));
        if (!st.exists) return 0;
        // As Ninja: a file dated 1970 (reproducible archives do that) exists.
        const std::int64_t t = st.mtimeNs == 0 ? 1 : ninjaTimestamp(st.mtimeNs);
        const auto it = overrides_.find(path);
        return it != overrides_.end() && it->second.first == t ? it->second.second : t;
    }

    // Most compiles read the same headers. Too old an answer (a header that
    // this phase writes later) is for Ninja to notice, see outOfDate.
    std::int64_t depMtime(std::uint32_t node) {
        auto& known = depMtimes_[node];
        std::int64_t t = known.load(std::memory_order_relaxed);
        if (t < 0) known.store(t = mtimeOf(depsLog_.nodes[node]), std::memory_order_relaxed);
        return t;
    }

    bool loadLogs() {
        const fs::path dir = platform::fromUtf8(g_.meta().buildDir);
        const auto log = platform::readFile(dir / ".ninja_log");
        logText_ = log ? *log : std::string();
        auto parsed = parseBuildLog(logText_);
        if (!parsed) return false;
        log_ = std::move(*parsed);
        if (auto d = platform::readFile(dir / ".ninja_deps"); d && !d->empty()) {
            depsLog_ = parseNinjaDepsLog(*d);
            if (!depsLog_.complete) return false;  // Ninja repairs it: nothing may follow a damaged record
            haveDepsLog_ = true;
            depMtimes_ = std::vector<std::atomic<std::int64_t>>(depsLog_.nodes.size());
            for (auto& t : depMtimes_) t = -1;
            for (std::uint32_t i = 0; i < depsLog_.nodes.size(); ++i)
                if (depsLog_.deps.contains(i)) depsOf_.emplace(depsLog_.nodes[i], i);
        }
        if (auto m = platform::readFile(dir / ".ninja_mtimes"))
            for (std::string_view rest = *m; !rest.empty();) {  // real, reported, path
                const auto nl = rest.find('\n');
                const std::string_view line = rest.substr(0, nl);
                rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
                const auto t1 = line.find('\t'), t2 = t1 == std::string_view::npos ? t1 : line.find('\t', t1 + 1);
                if (t2 == std::string_view::npos) continue;
                std::pair<std::int64_t, std::int64_t> v;
                std::from_chars(line.data(), line.data() + t1, v.first);
                std::from_chars(line.data() + t1 + 1, line.data() + t2, v.second);
                if (v.second <= 1) outdated_.emplace(std::string(line.substr(t2 + 1)), v.first);  // an output that a header edit changes
                else overrides_.emplace(std::string(line.substr(t2 + 1)), v);
            }
        return true;
    }

    template <class F>
    void forEachProducer(const graph::Action& a, F f) const {
        for (const auto* list : {&a.inputs, &a.implicitInputs, &a.orderOnly})
            for (auto id : *list)
                if (const auto p = g_.producerOf(id); p.valid()) f(p);
    }

    // Marks the steps the build needs and counts what each waits for. False
    // when there is nothing to look up.
    bool schedule() {
        steps_ = std::vector<Step>(g_.actions().size());
        std::vector<graph::ActionId> stack;
        auto need = [&](graph::ActionId id) {
            if (!id.valid() || steps_[id.v].needed) return;
            steps_[id.v].needed = true;
            ++needed_;
            stack.push_back(id);
        };
        if (o_.outputs.empty()) {
            for (const auto& t : g_.targets())
                for (auto out : t.outputs) need(g_.producerOf(out));
        } else {
            std::unordered_map<std::string_view, graph::ActionId> producers;
            for (const auto& a : g_.artifacts()) producers.emplace(a.path, a.producer);
            for (const auto& out : o_.outputs)
                if (auto it = producers.find(out); it != producers.end()) need(it->second);
        }
        while (!stack.empty()) {
            const auto id = stack.back();
            stack.pop_back();
            std::uint32_t waits = 0;
            forEachProducer(g_.action(id), [&](graph::ActionId p) {
                ++waits;
                need(p);
            });
            steps_[id.v].waitsFor = waits;
            if (waits == 0) ready_.push_back(id);
        }
        left_ = needed_;
        return needed_ != 0;
    }

    void work() {
        cache::Store store(root_);
        std::optional<cache::Remote> remote;
        if (remote_) remote.emplace(g_.meta().cacheRemote, platform::getEnv("WINDHOVER_CACHE_TOKEN").value_or(""),
                                    g_.meta().cacheRemoteWritable);
        std::unique_lock lock(mutex_);
        while (true) {
            wake_.wait(lock, [&] { return !ready_.empty() || left_ == 0; });
            if (ready_.empty()) return;
            const auto id = ready_.back();
            ready_.pop_back();
            lock.unlock();
            const State state = resolve(id, store, remote ? &*remote : nullptr);
            std::vector<graph::ActionId> next;
            const auto& a = g_.action(id);
            for (const auto* outs : {&a.outputs, &a.implicitOutputs})
                for (auto out : *outs)
                    for (auto c : g_.consumersOf(out)) {
                        Step& s = steps_[c.v];
                        if (!s.needed) continue;
                        if (state == State::Blocked) s.blocked = true;
                        if (state == State::Changed) s.inputsChanged = true;
                        if (--s.waitsFor == 0) next.push_back(c);
                    }
            lock.lock();
            ready_.insert(ready_.end(), next.begin(), next.end());
            if (--left_ == 0 || next.size() > 1) wake_.notify_all();
        }
    }

    // Whether Ninja would run the step (DependencyScan::RecomputeDirty). When
    // this says no and Ninja yes, the step runs under Ninja as usual.
    bool outOfDate(const graph::Action& a, const std::vector<std::string>& outs) {
        std::int64_t oldestOut = INT64_MAX, oldestLogged = INT64_MAX;
        for (const auto& out : outs) {
            const auto t = mtimeOf(out);
            const auto logged = log_.find(out);
            if (t == 0 || logged == log_.end()) return true;
            if (const auto o = outdated_.find(out); o != outdated_.end() && logged->second.mtime < o->second) return true;
            oldestOut = std::min(oldestOut, t);
            oldestLogged = std::min(oldestLogged, logged->second.mtime);
        }
        const std::int64_t limit = a.restat ? oldestLogged : std::min(oldestOut, oldestLogged);
        for (const auto* list : {&a.inputs, &a.implicitInputs})
            for (auto id : *list)
                if (const auto t = mtimeOf(rel(pathOf(id))); t == 0 || t > limit) return true;
        if (a.hasDeps || !a.depfile.empty()) {
            const auto it = depsOf_.find(outs.front());
            if (it == depsOf_.end()) return true;
            for (auto n : depsLog_.deps.at(it->second))
                if (const auto t = depMtime(n); t == 0 || t > limit) return true;
        }
        if (o_.commandsChanged) {
            const auto hash = ninjaCommandHash(ninjaCommand(g_, a, tools_));
            for (const auto& out : outs)
                if (log_.at(out).hash != hash) return true;
        }
        return false;
    }

    // Before a compile runs: its precompiled header in place of a placeholder.
    void fill(const graph::Action& a, cache::Store& store, cache::Remote* remote) {
        for (auto in : a.implicitInputs) {
            const auto p = g_.producerOf(in);
            if (!p.valid() || g_.action(p).kind != graph::ActionKind::Pch || steps_[p.v].runs) continue;
            const std::string path = rel(pathOf(in));
            std::unique_lock lock(fillMutex_);
            if (!fills_.insert(path).second) continue;  // done, or another thread is at it: before Ninja starts
            lock.unlock();
            if (!isPlaceholder(path)) continue;
            if (!fillPlaceholder(store, path, remoteFailed_ ? nullptr : remote)) {
                fill(g_.action(p), store, remote);  // the one it adds to
                std::lock_guard again(resultMutex_);
                unfilled_.insert(pathOf(g_.action(p).outputs.front()));
            }
            filled_ = true;
        }
    }

    State resolve(graph::ActionId id, cache::Store& store, cache::Remote* remote) {
        const State state = lookUp(id, store, remote);
        if (state == State::Blocked && !o_.fetchOnly) {
            steps_[id.v].runs = true;
            fill(g_.action(id), store, remote);
        }
        return state;
    }

    State lookUp(graph::ActionId id, cache::Store& store, cache::Remote* remote) {
        const graph::Action& a = g_.action(id);
        Step& step = steps_[id.v];
        if (step.blocked) return State::Blocked;
        if (a.kind == graph::ActionKind::Stamp) return step.inputsChanged ? State::Changed : State::Current;
        std::vector<std::string> outs;
        for (const auto* list : {&a.outputs, &a.implicitOutputs})
            for (auto out : *list) outs.push_back(rel(pathOf(out)));
        if (outs.empty()) return State::Blocked;
        if (!step.inputsChanged && !outOfDate(a, outs)) return State::Current;
        if (!o_.fetchOnly && !step.inputsChanged)
            if (auto ahead = takeAhead(g_, a, tools_)) {
                CachedRun run;
                run.deps = a.depfile.empty() ? CachedRun::Deps::Msvc : CachedRun::Deps::Gcc;
                run.depsPrefix = g_.meta().showIncludesPrefix;
                const State s = record(a, run, outs, ahead->output, std::move(ahead->depfile), 0);
                if (s == State::Current) diag::info("{} (compiled while you typed)", a.description);
                return s;
            }
        if (graph::isThinArchive(a)) return makeArchive(a, outs);
        if (a.cache == graph::ActionCache::None) return State::Blocked;

        const auto argv = commandArgv(g_, a, tools_);
        const auto at = std::ranges::find(argv, std::string("__cache"));
        if (at == argv.end()) return State::Blocked;
        CachedRun run;
        const auto cmd = parseCacheArgs(std::vector<std::string>(at + 1, argv.end()), run);
        if (!cmd || cmd->empty() || store.isQuarantined(ruleClass(run, *cmd))) return State::Blocked;
        ++candidates_;

        const fp::Hash256 k1 = firstKey(run, files_);
        const auto dirs = searchDirsFor(run, *cmd);
        auto hit = lookupLocal(store, k1, run, dirs, map_, files_, /*withPch=*/false);
        const bool askRemote = remote && !remoteFailed_;
        if (!hit && askRemote && (!run.pch || sharesPchObject(run))) {
            hit = lookupRemote(*remote, store, k1, run, dirs, map_, files_);
            noteFailure(*remote);
            if (!hit && !remoteFailed_) {
                std::lock_guard lock(resultMutex_);
                remoteMisses_ += k1.hex() + "\n";
            }
        }
        if (!hit) {
            if (!run.pch || run.deps == CachedRun::Deps::Msvc) return State::Blocked;
            // Its file is not here, but what is compiled with it can be looked
            // up. It is only built if one of those compiles is not cached.
            const auto key = knownPchKey(store, askRemote ? remote : nullptr, k1, run, dirs, map_, files_);
            if (askRemote) noteFailure(*remote);
            if (!key) return State::Blocked;
            for (const auto& out : outs) files_.set(out, key->first);
            if (o_.fetchOnly) return State::Changed;
            if (auto w = writePlaceholders(run, key->first, map_, {}); !w) {
                diag::debug("cache: {}", w.error().message);
                return State::Blocked;
            }
            std::string deps = "pch:";
            for (const auto& d : key->second) {
                deps += ' ';
                for (const char c : map_.toLocal(d.path)) {
                    if (c == ' ' || c == '#' || c == '\\') deps += '\\';
                    if (c == '$') deps += '$';
                    deps += c;
                }
            }
            return record(a, run, outs, {}, deps, 0);
        }
        if (!o_.fetchOnly && linkerWouldMiss(*hit, run)) return State::Blocked;  // the wrapper compiles it
        (hit->remote ? fetched_ : local_) += 1;
        bytes_ += hit->downloaded;

        if (o_.fetchOnly) {
            setFacts(*hit, run);
            return State::Changed;
        }
        if (shouldVerify(run, hit->remote) && (fill(a, store, remote), std::ranges::none_of(run.inputs, isPlaceholder)) && loadContents(store, *hit)) {
            platform::ProcessResult ran;
            Slot slot(cores_);
            // `rm -f` in front of Ninja's command: ar would add to an old archive.
            std::error_code ec;
            if (a.removeOutputFirst)
                for (const auto& out : outs) fs::remove(platform::fromUtf8(out), ec);
            const auto v = verifyHit(store, *hit, run, *cmd, map_, ctx_, ran);
            if (!v || *v == Verified::CommandFailed) return State::Blocked;
            const State s = record(a, run, outs, ran.output, std::nullopt, *v == Verified::Same ? 'H' : 'V');
            if (*v == Verified::Same) setFacts(*hit, run);
            return s;
        }
        if (auto r = restore(store, *hit, run, map_, /*withDepfile=*/false); !r) {
            diag::debug("cache: {}", r.error().message);
            return State::Blocked;
        }
        std::optional<std::string> depfile;
        for (std::size_t i = 0; i < hit->result.outputs.size(); ++i)
            if (hit->result.outputs[i].path == run.depfile) depfile = map_.toLocal(*hit->contents[i]);
        setFacts(*hit, run);
        return record(a, run, outs, hit->stdoutText, depfile, hit->remote ? 'R' : 'H');
    }

    // Thin archives are not cached; one of cached objects is written here, so
    // that the links behind it can be looked up.
    State makeArchive(const graph::Action& a, const std::vector<std::string>& outs) {
        if (o_.fetchOnly) return State::Changed;
        const fs::path out = platform::fromUtf8(outs.front());
        std::error_code ec;
        fs::remove(out, ec);
        fs::create_directories(out.parent_path(), ec);
        std::vector<std::string> members;
        for (auto id : a.inputs) members.push_back(rel(pathOf(id)));
        if (!WriteThinArchive(outs.front(), members)) {
            Slot slot(cores_);
            const auto ran = runCommand({}, commandArgv(g_, a, tools_), ctx_);
            if (!ran || ran->exitCode != 0) return State::Blocked;  // Ninja runs it again and reports it
        }
        return record(a, {}, outs, {}, std::nullopt, 0);
    }

    // The outputs' content, known without reading them back (a preserved file
    // may be the old, equivalent one).
    void setFacts(const Hit& hit, const CachedRun& run) {
        for (const auto& out : hit.result.outputs)
            if (o_.fetchOnly || !std::ranges::contains(run.preserve, out.path)) 
                files_.set(out.path, run.pch && !pchKeyedByContent(run) && !sharesPchObject(run) ? hit.key : out.digest);
        if (sharesPchObject(run))
            for (const auto& out : run.outputs)
                if (isPch(out)) files_.set(out, hit.key);
    }

    // Writes down what Ninja would after running the step. `depfile`: its
    // text, or nullopt to read (and remove) the file the command wrote.
    State record(const graph::Action& a, const CachedRun& run, const std::vector<std::string>& outs, const std::string& output,
                 std::optional<std::string> depfile, char code) {
        if (!depfile && !run.depfile.empty()) {
            const fs::path p = platform::fromUtf8(run.depfile);
            if (auto text = platform::readFile(p)) depfile = std::move(*text);
            else return State::Blocked;
            std::error_code ec;
            fs::remove(p, ec);
        }
        Reported said = reportedBy(run, depfile.value_or(""), output);
        if (said.deps.size() > DepsWriter::kMaxDeps) return State::Blocked;
        // Ninja logs when the command started: later changes of its inputs
        // rerun it. Inputs this phase wrote are newer than the build's start.
        std::int64_t stamp = ninjaTimestamp(o_.startStamp);
        std::vector<std::int64_t> mtimes;
        for (const auto& out : outs) {
            mtimes.push_back(mtimeOf(out));
            if (mtimes.back() == 0) return State::Blocked;
        }
        const std::uint64_t hash = ninjaCommandHash(ninjaCommand(g_, a, tools_));

        std::lock_guard lock(resultMutex_);
        auto consider = [&](const std::string& path) {
            if (auto it = written_.find(path); it != written_.end()) stamp = std::max(stamp, it->second);
        };
        for (const auto* list : {&a.inputs, &a.implicitInputs})
            for (auto in : *list) consider(rel(pathOf(in)));
        for (const auto& d : said.deps) consider(d);
        for (std::size_t i = 0; i < outs.size(); ++i) {
            written_[outs[i]] = mtimes[i];
            newLog_ += std::format("0\t0\t{}\t{}\t{:x}\n", stamp, outs[i], hash);
        }
        if (run.deps != CachedRun::Deps::None) newDeps_.push_back({outs.front(), mtimes.front(), std::move(said.deps)});
        if (code) cacheLog_ += std::format("{} {}\n", code, run.outputs.empty() ? std::string("-") : run.outputs.front());
        if (!said.shown.empty()) diag::write(diag::Stream::Out, said.shown);
        return State::Current;
    }

    void noteFailure(const cache::Remote& remote) {
        if (remote.failed() && !remoteFailed_.exchange(true)) markRemoteDown(root_, remote.lastError());
    }

    void finish() {
        stats_ = {candidates_, local_, fetched_, bytes_, remoteFailed_};
        stats_.filledPchs = filled_;
        for (const auto id : g_.actions().empty() ? std::vector<graph::ActionId>{} : g_.topoOrder())
            if (steps_[id.v].runs && g_.action(id).kind == graph::ActionKind::Compile) ++stats_.compilesLeft;
        stats_.pchsToMake = std::move(unfilled_);
        const fs::path dir = platform::fromUtf8(g_.meta().buildDir);
        if (o_.fetchOnly) return;
        if (!remoteMisses_.empty()) (void)platform::atomicWriteUnflushed(dir / "remote-misses.txt", remoteMisses_);
        if (newLog_.empty()) return;
        auto append = [&](const char* name, const std::string& bytes) {
            std::ofstream f(dir / name, std::ios::app | std::ios::binary);
            f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return static_cast<bool>(f.flush());
        };
        stats_.wroteLogs = true;
        if (!cacheLog_.empty()) append("cache.log", cacheLog_);
        // The deps first: an output in the log whose deps are missing would
        // be rebuilt, one whose deps are old would not.
        DepsWriter deps(depsLog_.nodes);
        if (deps.size() != depsLog_.nodes.size()) return;  // a repeated node: damaged
        for (const auto& d : newDeps_) deps.add(d.output, d.mtime, d.deps);
        std::string bytes = haveDepsLog_ ? std::string() : std::string("# ninjadeps\n\x04\0\0\0", 16);
        if (!newDeps_.empty() && !append(".ninja_deps", bytes + deps.bytes())) return;
        if (logText_.empty()) logText_ = "# ninja log v6\n";
        else logText_.clear();
        append(".ninja_log", logText_ + newLog_);
    }

    // One of as many running commands as there are cores.
    struct Slot {
        std::counting_semaphore<>& s;
        explicit Slot(std::counting_semaphore<>& sem) : s(sem) { s.acquire(); }
        ~Slot() { s.release(); }
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;
    };
    struct NewDeps {
        std::string output;
        std::int64_t mtime = 0;
        std::vector<std::string> deps;
    };

    const graph::Graph& g_;
    const Tools& tools_;
    const RestoreOptions& o_;
    fs::path root_;  // the cache folder
    RootMap map_;
    FileFacts files_;
    CommandContext ctx_;
    std::counting_semaphore<> cores_;
    bool remote_ = false;

    std::string logText_;
    std::unordered_map<std::string, LoggedCommand> log_;
    NinjaDepsLog depsLog_;
    bool haveDepsLog_ = false;
    std::vector<std::atomic<std::int64_t>> depMtimes_;  // per node; -1: not asked yet
    std::unordered_map<std::string, std::uint32_t> depsOf_;  // output -> node
    std::unordered_map<std::string, std::pair<std::int64_t, std::int64_t>> overrides_;
    std::unordered_map<std::string, std::int64_t> outdated_;  // output -> make it again unless that was done since

    std::vector<Step> steps_;
    std::mutex mutex_;  // ready_, left_
    std::condition_variable wake_;
    std::vector<graph::ActionId> ready_;
    std::size_t needed_ = 0, left_ = 0;

    std::mutex fillMutex_;
    std::set<std::string> fills_;  // precompiled headers that some compile reads
    std::atomic<bool> filled_{false};

    std::mutex resultMutex_;  // the rest
    std::set<std::string> unfilled_;
    std::unordered_map<std::string, std::int64_t> written_;
    std::vector<NewDeps> newDeps_;
    std::string newLog_, cacheLog_, remoteMisses_;
    std::atomic<std::size_t> candidates_{0}, local_{0}, fetched_{0};
    std::atomic<std::uint64_t> bytes_{0};
    std::atomic<bool> remoteFailed_{false};
    RestoreStats stats_;
};

}  // namespace

std::set<std::string> fillPlaceholders(const graph::Graph& g) {
    std::set<std::string> unfilled;
    const WorkingFolder here(platform::fromUtf8(g.meta().root));
    const auto root = cache::defaultRoot();
    for (const auto& a : g.actions())
        for (const auto* list : {&a.outputs, &a.implicitOutputs})
            for (auto out : *list) {
                if (a.kind != graph::ActionKind::Pch) continue;
                const std::string path = fp::relativeTo(g.artifact(out).path, g.meta().root, kWindows);
                if (!isPlaceholder(path)) continue;
                std::optional<cache::Store> store;
                if (root) store.emplace(*root);
                if (!store || !fillPlaceholder(*store, path)) unfilled.insert(g.artifact(a.outputs.front()).path);
            }
    return unfilled;
}

RestoreStats restoreFromCache(const graph::Graph& g, const Tools& tools, const RestoreOptions& o) {
    if (!g.meta().ownCache && !compiledAhead(g)) return {};
    std::error_code ec;
    fs::remove(platform::fromUtf8(g.meta().buildDir) / "remote-misses.txt", ec);  // of an earlier build
    const auto root = cache::defaultRoot();
    if (!root || !isVendoredNinja(tools)) return {};
    // Cache paths are relative to the project root, where Ninja runs the steps.
    const WorkingFolder here(platform::fromUtf8(g.meta().root));
    if (here.ec) return {};
    return Phase(g, tools, o, *root).run();
}

}  // namespace windhover::exec
