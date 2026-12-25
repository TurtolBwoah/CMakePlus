// `cmakeplus __cache`: runs one action through CMake+'s own cache (Doc 7 §7.12).
#include <cmakeplus/exec/ninja.hpp>

#include <cmakeplus/cache/cache.hpp>
#include <cmakeplus/cache/remote.hpp>
#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <random>
#include <atomic>
#include <sstream>
#include <system_error>
#include <mutex>
#include <thread>

namespace cmakeplus::exec {

namespace fs = std::filesystem;

namespace {

struct Snapshot {
    std::string path;
    std::string content;
    std::int64_t mtime = 0;
    bool existed = false;
};

std::vector<Snapshot> snapshot(const std::vector<std::string>& files) {
    std::vector<Snapshot> out;
    for (const auto& f : files) {
        Snapshot b;
        b.path = f;
        const auto st = platform::statFile(platform::fromUtf8(f));
        if (st.exists)
            if (auto c = platform::readFile(platform::fromUtf8(f))) {
                b.content = std::move(*c);
                b.mtime = st.mtimeNs;
                b.existed = true;
            }
        out.push_back(std::move(b));
    }
    return out;
}

// Files whose new content is equivalent to the old keep their old mtime
// (Ninja's restat then prunes their consumers).
void restoreMtimes(const std::vector<Snapshot>& before) {
    for (const auto& b : before) {
        if (!b.existed) continue;
        auto now = platform::readFile(platform::fromUtf8(b.path));
        if (now && outputsEquivalent(b.content, *now))
            if (auto s = platform::setMtime(platform::fromUtf8(b.path), b.mtime); !s) diag::warn("{}", s.error().message);
    }
}

void appendLog(const std::string& log, char what, const CachedRun& r) {
    if (log.empty()) return;
    std::ofstream out(platform::fromUtf8(log), std::ios::app | std::ios::binary);
    out << what << ' ' << (r.outputs.empty() ? std::string("-") : r.outputs.front()) << '\n';
}

bool isExecutable(const fs::path& p) {
    std::error_code ec;
    const auto perms = fs::status(p, ec).permissions();
    return !ec && (perms & fs::perms::owner_exec) != fs::perms::none;
}

// The sampling verifier's rate (Doc 7 §7.5): 1% of local hits and 5% of
// remote hits by default; CMAKEPLUS_CACHE_VERIFY=<rate> sets both.
double verifyRate(bool remoteHit) {
    if (auto v = platform::getEnv("CMAKEPLUS_CACHE_VERIFY")) {
        try {
            return std::clamp(std::stod(*v), 0.0, 1.0);
        } catch (...) {
        }
    }
    return remoteHit ? 0.05 : 0.01;
}

// The verifier's "rule class": the tool and the kind of output, e.g.
// "g++ -> .o". A verification mismatch turns caching off for the class.
std::string ruleClass(const CachedRun& run, const std::vector<std::string>& argv) {
    std::string tool = platform::toUtf8(platform::fromUtf8(argv.front()).filename());
    std::string ext = run.outputs.empty() ? std::string() : platform::toUtf8(platform::fromUtf8(run.outputs.front()).extension());
    return std::format("{} -> {}", tool, ext.empty() ? std::string("(no extension)") : ext);
}

// Outputs that are valid but not byte-reproducible: never verified.
bool reproducible(const CachedRun& run) {
    return std::ranges::none_of(run.outputs, [](const std::string& o) { return o.ends_with(".gch") || o.ends_with(".pch"); });
}

// K1 (Doc 7 §7.2): schema, the action identity (tool fingerprint, argv,
// environment, paths, working folder) and the content of declared inputs.
fp::Hash256 firstKey(const CachedRun& r) {
    fp::Hasher h;
    h.field("schema", cache::kSchema);
    h.field("identity", r.identity);
    for (const auto& in : r.inputs) {
        h.field("in", in);
        if (auto c = fp::hashFile(platform::fromUtf8(in))) h.field("content", *c);
        else h.field("missing", in);
    }
    return h.finish();
}

// K2 for a candidate dependency set, or nullopt when a file is missing or a
// header that would now shadow one of them exists (include resolution changed).
// Portable mode (Doc 7 §7.6): recorded dependency paths and depfile contents
// name the project root as $SRC; `root` is empty otherwise.
struct RootMap {
    std::string root;
    [[nodiscard]] std::string toPortable(std::string_view s) const { return fp::mapRoot(s, root, "$SRC"); }
    [[nodiscard]] std::string toLocal(std::string_view s) const {
        return root.empty() ? std::string(s) : fp::mapRoot(s, "$SRC", root);
    }
};

// Whether an earlier search folder holds a file of the header's name.
bool shadowed(const cache::DepEntry& d, const std::vector<std::string>& searchDirs) {
    for (int j = 0; j < d.searchIndex && j < static_cast<int>(searchDirs.size()); ++j)
        if (platform::statFile(platform::fromUtf8(searchDirs[static_cast<std::size_t>(j)] + "/" + d.relName)).exists)
            return true;
    return false;
}

std::optional<fp::Hash256> secondKey(const fp::Hash256& k1, const cache::DepSet& set,
                                     const std::vector<std::string>& searchDirs, const RootMap& map) {
    fp::Hasher h;
    h.field("k1", k1);
    for (const auto& d : set) {
        if (shadowed(d, searchDirs)) return std::nullopt;
        auto c = fp::hashFile(platform::fromUtf8(map.toLocal(d.path)));
        if (!c) return std::nullopt;
        h.field("dep", d.path);
        h.field("content", *c);
    }
    return h.finish();
}

// Fetches every blob of a result (verified); nullopt if any is missing.
struct Fetched {
    std::vector<std::string> contents;  // parallel to result.outputs
    std::string stdoutText;
};
std::optional<Fetched> fetch(cache::Store& store, const cache::ActionResult& r) {
    Fetched f;
    for (const auto& o : r.outputs) {
        auto c = store.getBlob(o.digest);
        if (!c) return std::nullopt;
        f.contents.push_back(std::move(*c));
    }
    if (r.stdoutDigest) {
        auto c = store.getBlob(*r.stdoutDigest);
        if (!c) return std::nullopt;
        f.stdoutText = std::move(*c);
    }
    return f;
}

Result<void> restore(const cache::ActionResult& r, const Fetched& f, const CachedRun& run, const RootMap& map) {
    for (std::size_t i = 0; i < r.outputs.size(); ++i) {
        const auto& o = r.outputs[i];
        const fs::path p = platform::fromUtf8(o.path);
        // An equivalent file already in place keeps its mtime (early cutoff).
        if (std::ranges::contains(run.preserve, o.path))
            if (auto old = platform::readFile(p); old && outputsEquivalent(*old, f.contents[i])) continue;
        // A depfile names this checkout's files again.
        const std::string content = o.path == run.depfile ? map.toLocal(f.contents[i]) : f.contents[i];
        if (auto w = platform::atomicWrite(p, content); !w) return w;
        if (o.executable) {
            std::error_code ec;
            fs::permissions(p, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                            fs::perm_options::add, ec);
        }
    }
    return {};
}

// A result may only write this action's own outputs (a remote, or a damaged
// local entry, must not name other paths).
bool outputsMatch(const cache::ActionResult& r, const CachedRun& run) {
    if (r.outputs.size() != run.outputs.size()) return false;
    for (const auto& o : r.outputs)
        if (!std::ranges::contains(run.outputs, o.path)) return false;
    return true;
}

// Where the compiler looks for a header, in order: for quoted includes the
// including file's folder comes first (the sources' folders here), then the
// command line's folders. A dependency found later in this list is
// recorded with its name, so a new file of that name in an earlier folder
// (a shadowing header) makes the cached result unusable.
std::vector<std::string> searchDirsFor(const CachedRun& run, const std::vector<std::string>& argv) {
    std::vector<std::string> searchDirs;
    if (run.direct && run.deps != CachedRun::Deps::None) {
        for (const auto& in : run.inputs) {
            std::string dir = fp::normalizePath(platform::toUtf8(platform::fromUtf8(in).parent_path()));
            if (dir.empty()) dir = ".";
            if (!std::ranges::contains(searchDirs, dir)) searchDirs.push_back(std::move(dir));
        }
        for (auto& d : cache::includeSearchDirs(argv)) searchDirs.push_back(std::move(d));
    }
    return searchDirs;
}

struct Hit {
    fp::Hash256 key;
    cache::ActionResult result;
    Fetched fetched;
};

std::optional<Hit> tryLocalKey(cache::Store& store, const fp::Hash256& k, const CachedRun& run) {
    auto r = store.getAction(k);
    if (!r || r->exitCode != 0 || !outputsMatch(*r, run)) return std::nullopt;
    auto f = fetch(store, *r);
    if (!f) return std::nullopt;
    return Hit{k, std::move(*r), std::move(*f)};
}

std::optional<Hit> lookupLocal(cache::Store& store, const fp::Hash256& k1, const CachedRun& run,
                               const std::vector<std::string>& searchDirs, const RootMap& map) {
    if (!run.direct) return tryLocalKey(store, k1, run);
    for (const auto& set : store.getManifest(k1))
        if (auto k2 = secondKey(k1, set, searchDirs, map))
            if (auto h = tryLocalKey(store, *k2, run)) return h;
    return std::nullopt;
}

// Downloads a remote result into the local store. `bytes` counts what came down.
std::optional<Hit> pullRemote(cache::Remote& remote, cache::Store& store, const fp::Hash256& key, const CachedRun& run,
                              std::uint64_t* bytes) {
    auto rr = remote.getAction(key);
    if (!rr || rr->exitCode != 0) return std::nullopt;
    Hit h{key, {}, {}};
    auto get = [&](const cache::RemoteDigest& d) -> std::optional<std::pair<std::string, fp::Hash256>> {
        auto c = remote.getBlob(d);
        if (!c) return std::nullopt;
        auto ld = store.putBlob(*c);
        if (!ld) return std::nullopt;
        if (bytes) *bytes += c->size();
        return std::pair{std::move(*c), *ld};
    };
    for (const auto& o : rr->outputs) {
        auto c = get(o.digest);
        if (!c) return std::nullopt;
        h.result.outputs.push_back({o.path, c->second, c->first.size(), o.executable});
        h.fetched.contents.push_back(std::move(c->first));
    }
    if (rr->stdoutDigest) {
        auto c = get(*rr->stdoutDigest);
        if (!c) return std::nullopt;
        h.result.stdoutDigest = c->second;
        h.fetched.stdoutText = std::move(c->first);
    }
    if (!outputsMatch(h.result, run)) return std::nullopt;
    (void)store.putAction(key, h.result);
    return h;
}

std::optional<Hit> lookupRemote(cache::Remote& remote, cache::Store& store, const fp::Hash256& k1, const CachedRun& run,
                                const std::vector<std::string>& searchDirs, const RootMap& map, std::uint64_t* bytes) {
    if (!run.direct) return pullRemote(remote, store, k1, run, bytes);
    auto mr = remote.getAction(cache::manifestKey(k1));
    if (!mr || mr->outputs.size() != 1) return std::nullopt;
    auto text = remote.getBlob(mr->outputs.front().digest);
    if (!text) return std::nullopt;
    auto sets = cache::decodeManifest(*text);
    if (!sets) return std::nullopt;
    for (const auto& set : *sets)
        if (auto k2 = secondKey(k1, set, searchDirs, map))
            if (auto h = pullRemote(remote, store, *k2, run, bytes)) {
                (void)store.addToManifest(k1, set);
                return h;
            }
    return std::nullopt;
}

// After a remote failure, later actions skip the remote for a minute instead
// of each waiting for its timeout.
bool remoteRecentlyDown(const fs::path& root) {
    std::error_code ec;
    const auto t = fs::last_write_time(root / "remote-down", ec);
    return !ec && fs::file_time_type::clock::now() - t < std::chrono::seconds(60);
}

void markRemoteDown(const fs::path& root, const cache::Remote& remote) {
    diag::debug("cache: remote failed: {}", remote.lastError());
    (void)platform::atomicWrite(root / "remote-down", remote.lastError() + "\n");
}

}  // namespace

Result<int> runCached(const CachedRun& run, const std::vector<std::string>& argv) {
    if (argv.empty()) return diag::fail("", "__cache: no command given");
    const auto root = cache::defaultRoot();
    auto runPlain = [&]() -> Result<int> {
        const auto before = snapshot(run.preserve);
        platform::ProcessSpec spec;
        spec.exe = platform::fromUtf8(argv.front());
        spec.args.assign(argv.begin() + 1, argv.end());
        spec.captureOutput = true;
        auto r = platform::runProcess(spec);
        if (!r) return std::unexpected(r.error());
        diag::write(diag::Stream::Out, r->output);
        if (r->exitCode == 0) restoreMtimes(before);
        return r->exitCode;
    };
    if (!root) return runPlain();
    cache::Store store(*root);
    const std::string rule = ruleClass(run, argv);
    if (store.isQuarantined(rule)) {
        diag::debug("cache: {} is quarantined after a verification mismatch (see `cmakeplus cache`)", rule);
        appendLog(run.log, 'Q', run);
        return runPlain();
    }
    RootMap map;
    if (run.portable) {
        std::error_code ec;
        map.root = fp::normalizePath(platform::toUtf8(fs::current_path(ec)));  // ninja runs in the project root
    }

    const fp::Hash256 k1 = firstKey(run);
    const auto searchDirs = searchDirsFor(run, argv);

    // Lookup.
    std::optional<Hit> found = lookupLocal(store, k1, run, searchDirs, map);

    // Remote (Doc 7 §7.10): consulted on a local miss; what it returns is
    // verified (SHA-256 per blob) and kept in the local store.
    std::optional<cache::Remote> remote;
    bool remoteError = false;
    if (!run.remote.empty()) {
        if (remoteRecentlyDown(*root)) remoteError = true;
        else remote.emplace(run.remote, platform::getEnv("CMAKEPLUS_CACHE_TOKEN").value_or(""), run.remoteWritable);
    }
    bool remoteHit = false;
    if (!found && remote) {
        found = lookupRemote(*remote, store, k1, run, searchDirs, map, nullptr);
        remoteHit = found.has_value();
        if (remote->failed()) {
            markRemoteDown(*root, *remote);
            remoteError = true;
        }
    }
    std::optional<fp::Hash256> hitKey;
    std::optional<cache::ActionResult> hit;
    std::optional<Fetched> fetched;
    if (found) {
        hitKey = found->key;
        hit = std::move(found->result);
        fetched = std::move(found->fetched);
    }
    if (remoteError) appendLog(run.log, 'E', run);

    if (hit) {
        // The sampling verifier (Doc 7 §7.5): now and then, run the action
        // anyway and compare.
        static thread_local std::mt19937_64 rng{std::random_device{}()};
        const double rate = reproducible(run) ? verifyRate(remoteHit) : 0.0;
        if (rate > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < rate) {
            auto code = runPlain();
            if (!code || *code != 0) return code;
            for (std::size_t i = 0; i < hit->outputs.size(); ++i) {
                auto now = platform::readFile(platform::fromUtf8(hit->outputs[i].path));
                if (now && hit->outputs[i].path == run.depfile) now = map.toPortable(*now);
                if (!now || !outputsEquivalent(*now, fetched->contents[i])) {
                    if (auto q = store.quarantine(rule, hit->outputs[i].path, fetched->contents[i], now.value_or("")); !q)
                        diag::debug("{}", q.error().message);
                    diag::warn("cache: verification mismatch for {}: the cached copy differs from a fresh build. "
                               "Caching is now off for {} steps; `cmakeplus cache` shows where both copies are kept "
                               "(please report this with them), `cmakeplus cache clear` turns it back on.",
                               hit->outputs[i].path, rule);
                    appendLog(run.log, 'V', run);
                    return 0;
                }
            }
            // Equivalent is not always equal (MSVC stamps objects without
            // /Brepro): put the cached bytes back, mtime unchanged, so later
            // steps' keys match what a plain hit would give.
            for (std::size_t i = 0; i < hit->outputs.size(); ++i) {
                const fs::path p = platform::fromUtf8(hit->outputs[i].path);
                if (hit->outputs[i].path == run.depfile) continue;  // compared in portable form above
                const auto st = platform::statFile(p);
                if (auto now = platform::readFile(p); now && *now == fetched->contents[i]) continue;
                if (auto w = platform::atomicWrite(p, fetched->contents[i]); !w) return std::unexpected(w.error());
                if (st.exists) (void)platform::setMtime(p, st.mtimeNs);
            }
            appendLog(run.log, 'H', run);
            return 0;
        }
        if (auto r = restore(*hit, *fetched, run, map); !r) return std::unexpected(r.error());
        diag::write(diag::Stream::Out, fetched->stdoutText);
        appendLog(run.log, remoteHit ? 'R' : 'H', run);
        return 0;
    }

    // Miss: run, then store what it produced.
#ifdef _WIN32
    waitForNewSecond(run.outputs);
#endif
    const auto start = fs::file_time_type::clock::now();
    const auto before = snapshot(run.preserve);
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(argv.front());
    spec.args.assign(argv.begin() + 1, argv.end());
    spec.captureOutput = true;
    auto pr = platform::runProcess(spec);
    if (!pr) return std::unexpected(pr.error());
    diag::write(diag::Stream::Out, pr->output);
    if (pr->exitCode != 0) {
        appendLog(run.log, 'F', run);
        return pr->exitCode;  // failed actions are never stored (Doc 7 §7.5)
    }
    restoreMtimes(before);

    auto noStore = [&](std::string_view why) {
        diag::debug("cache: not storing {}: {}", run.outputs.empty() ? "-" : run.outputs.front(), why);
        appendLog(run.log, 'M', run);
        return 0;
    };
    cache::ActionResult result;
    std::vector<std::string> contents;
    for (const auto& out : run.outputs) {
        auto content = platform::readFile(platform::fromUtf8(out));
        if (!content) return noStore("an output is missing");
        if (out == run.depfile) content = map.toPortable(*content);
        auto digest = store.putBlob(*content);
        if (!digest) return noStore(digest.error().message);
        result.outputs.push_back({out, *digest, content->size(), isExecutable(platform::fromUtf8(out))});
        contents.push_back(std::move(*content));
    }
    if (!pr->output.empty()) {
        auto d = store.putBlob(pr->output);
        if (!d) return noStore(d.error().message);
        result.stdoutDigest = *d;
    }

    fp::Hash256 key = k1;
    cache::DepSet set;
    if (run.direct) {
        std::vector<std::string> deps;
        if (run.deps == CachedRun::Deps::Gcc && !run.depfile.empty()) {
            auto text = platform::readFile(platform::fromUtf8(run.depfile));
            if (!text) return noStore("no depfile");
            deps = cache::parseDepfile(*text);
        } else if (run.deps == CachedRun::Deps::Msvc) {
            deps = cache::parseShowIncludes(pr->output, run.depsPrefix);
            // /FC prints absolute paths; inputs and search dirs are relative
            // to the build folder, and a shadowing check needs them to match.
            std::error_code hereEc;
            const std::string here = platform::toUtf8(fs::current_path(hereEc));
            if (!hereEc)
                for (auto& d : deps) d = fp::relativeTo(d, here, /*caseInsensitive=*/true);
        }
        std::ranges::sort(deps);
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        // File clocks can be coarse (a few ms): treat anything written just
        // before the compile started as possibly written during it.
        const auto recent = start - std::chrono::milliseconds(100);
        // Generated headers in the build folder were written by steps that
        // finished before this one started (Ninja orders them; E2101 catches
        // the rest), so a fresh mtime there is not an edit.
        std::error_code cwdEc;
        const std::string cwd = platform::toUtf8(fs::current_path(cwdEc));
        std::string buildDir;
        if (!run.log.empty() && !cwdEc)
            buildDir = fp::joinPath(cwd, platform::toUtf8(platform::fromUtf8(run.log).parent_path())) + '/';
        for (auto& d : deps) {
            if (std::ranges::contains(run.inputs, d)) continue;  // already in K1
            // A header edited while the compiler ran may not match the object.
            std::error_code ec;
            const auto mtime = fs::last_write_time(platform::fromUtf8(d), ec);
            if (ec) return noStore("a dependency disappeared");
            const bool generated = !buildDir.empty() && fp::joinPath(cwd, d).starts_with(buildDir);
            if (mtime >= recent && !generated) return noStore("a dependency changed during the compile");
            auto entries = cache::describeDep(d, searchDirs);
            for (std::size_t i = 0; i < entries.size(); ++i) {
                // Shadowed right after the compile: it was not found by this name.
                if (i > 0 && shadowed(entries[i], searchDirs)) continue;
                entries[i].path = map.toPortable(entries[i].path);
                set.push_back(std::move(entries[i]));
            }
        }
        auto k2 = secondKey(k1, set, searchDirs, map);
        if (!k2) return noStore("dependencies changed");
        key = *k2;
    }
    if (auto w = store.putAction(key, result); !w) return noStore(w.error().message);
    if (run.direct)
        if (auto w = store.addToManifest(k1, set); !w) return noStore(w.error().message);
    // Upload (CI, or [cache] mode = "read-write"): blobs, then the result,
    // then the manifest that leads to it.
    if (remote && remote->writable() && !remote->failed()) {
        cache::RemoteResult rr;
        bool ok = true;
        for (std::size_t i = 0; i < result.outputs.size() && ok; ++i) {
            auto d = remote->putBlob(contents[i]);
            ok = d.has_value();
            if (ok) rr.outputs.push_back({result.outputs[i].path, *d, result.outputs[i].executable});
        }
        if (ok && !pr->output.empty()) {
            auto d = remote->putBlob(pr->output);
            ok = d.has_value();
            if (ok) rr.stdoutDigest = *d;
        }
        ok = ok && remote->putAction(key, rr);
        if (ok && run.direct) {
            auto d = remote->putBlob(cache::encode(store.getManifest(k1)));
            ok = d && remote->putAction(cache::manifestKey(k1), cache::RemoteResult{{{"cmakeplus-manifest", *d, false}}, 0, {}});
        }
        if (remote->failed()) {
            markRemoteDown(*root, *remote);
            appendLog(run.log, 'E', run);
        }
        appendLog(run.log, ok ? 'U' : 'S', run);
        return 0;
    }
    appendLog(run.log, 'S', run);
    return 0;
}

PrefetchStats prefetchRemote(const graph::Graph& g, const Tools& tools, unsigned threads) {
    PrefetchStats st;
    const auto root = cache::defaultRoot();
    if (!root || !g.meta().ownCache || g.meta().cacheRemote.empty() || remoteRecentlyDown(*root)) return st;
    // Steps Ninja will likely run: an output missing or older than a declared
    // input. shortcut: header-only edits are not seen here (the step still
    // asks the remote itself); reading .ninja_deps would catch them.
    // Cache paths are relative to the root, as Ninja (-C root) runs them.
    std::error_code ec;
    const auto cwd = fs::current_path(ec);
    fs::current_path(platform::fromUtf8(g.meta().root), ec);
    if (ec) return st;
    struct RestoreCwd {
        fs::path p;
        ~RestoreCwd() {
            std::error_code e;
            fs::current_path(p, e);
        }
    } restoreCwd{cwd};
    std::vector<std::pair<CachedRun, std::vector<std::string>>> work;
    for (const auto& a : g.actions()) {
        if (a.cache == graph::ActionCache::None) continue;
        // Steps whose inputs are not built yet (links of fresh objects) have
        // no key until then: their wrapper asks the remote when it runs.
        std::int64_t newestIn = 0;
        bool inputsReady = true;
        for (const auto* list : {&a.inputs, &a.implicitInputs})
            for (auto id : *list) {
                const auto in = platform::statFile(platform::fromUtf8(g.artifact(id).path));
                inputsReady = inputsReady && in.exists;
                newestIn = std::max(newestIn, in.mtimeNs);
            }
        if (!inputsReady) continue;
        const bool stale = std::ranges::any_of(a.outputs, [&](graph::ArtifactId id) {
            const auto o = platform::statFile(platform::fromUtf8(g.artifact(id).path));
            return !o.exists || o.mtimeNs < newestIn;
        });
        if (!stale) continue;
        const auto argv = commandArgv(g, a, tools);
        const auto at = std::ranges::find(argv, std::string("__cache"));
        if (at == argv.end()) continue;
        CachedRun run;
        auto cmd = parseCacheArgs(std::vector<std::string>(at + 1, argv.end()), run);
        if (!cmd || cmd->empty()) continue;
        work.emplace_back(std::move(run), std::move(*cmd));
    }
    st.candidates = work.size();
    if (work.empty()) return st;

    RootMap map;
    if (g.meta().cachePortable) map.root = fp::normalizePath(platform::toUtf8(fs::current_path(ec)));
    std::atomic<std::size_t> next{0}, local{0}, fetched{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<bool> failed{false};
    std::string failure;
    std::mutex failureMutex;
    {
        std::vector<std::thread> pool;  // not jthread: libc++ 18 lacks it
        const unsigned n = std::max(1u, std::min<unsigned>(threads, static_cast<unsigned>(work.size())));
        for (unsigned t = 0; t < n; ++t)
            pool.emplace_back([&] {
                cache::Store store(*root);
                cache::Remote remote(g.meta().cacheRemote, platform::getEnv("CMAKEPLUS_CACHE_TOKEN").value_or(""), false);
                for (std::size_t i; !failed && (i = next++) < work.size();) {
                    const auto& [run, argv] = work[i];
                    if (store.isQuarantined(ruleClass(run, argv))) continue;
                    const fp::Hash256 k1 = firstKey(run);
                    const auto dirs = searchDirsFor(run, argv);
                    if (lookupLocal(store, k1, run, dirs, map)) {
                        ++local;
                        continue;
                    }
                    std::uint64_t b = 0;
                    if (lookupRemote(remote, store, k1, run, dirs, map, &b)) ++fetched;
                    bytes += b;
                    if (remote.failed() && !failed.exchange(true)) {
                        std::lock_guard lock(failureMutex);
                        failure = remote.lastError();
                    }
                }
            });
        for (auto& t : pool) t.join();
    }
    st.local = local;
    st.fetched = fetched;
    st.bytes = bytes;
    st.remoteFailed = failed;
    if (failed) {
        diag::debug("cache: remote failed: {}", failure);
        (void)platform::atomicWrite(*root / "remote-down", failure + "\n");
    }
    return st;
}

}  // namespace cmakeplus::exec
