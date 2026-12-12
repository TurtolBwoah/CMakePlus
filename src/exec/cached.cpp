// `cmakeplus __cache`: runs one action through CMake+'s own cache (Doc 7 §7.12).
#include <cmakeplus/exec/ninja.hpp>

#include <cmakeplus/cache/cache.hpp>
#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <random>
#include <sstream>
#include <system_error>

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

double verifyRate() {
    if (auto v = platform::getEnv("CMAKEPLUS_CACHE_VERIFY")) {
        try {
            return std::clamp(std::stod(*v), 0.0, 1.0);
        } catch (...) {
        }
    }
    return 0.0;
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
std::optional<fp::Hash256> secondKey(const fp::Hash256& k1, const cache::DepSet& set,
                                     const std::vector<std::string>& searchDirs) {
    fp::Hasher h;
    h.field("k1", k1);
    for (const auto& d : set) {
        for (int j = 0; j < d.searchIndex && j < static_cast<int>(searchDirs.size()); ++j)
            if (platform::statFile(platform::fromUtf8(searchDirs[static_cast<std::size_t>(j)] + "/" + d.relName)).exists)
                return std::nullopt;
        auto c = fp::hashFile(platform::fromUtf8(d.path));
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

Result<void> restore(const cache::ActionResult& r, const Fetched& f, const CachedRun& run) {
    for (std::size_t i = 0; i < r.outputs.size(); ++i) {
        const auto& o = r.outputs[i];
        const fs::path p = platform::fromUtf8(o.path);
        // An equivalent file already in place keeps its mtime (early cutoff).
        if (std::ranges::contains(run.preserve, o.path))
            if (auto old = platform::readFile(p); old && outputsEquivalent(*old, f.contents[i])) continue;
        if (auto w = platform::atomicWrite(p, f.contents[i]); !w) return w;
        if (o.executable) {
            std::error_code ec;
            fs::permissions(p, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                            fs::perm_options::add, ec);
        }
    }
    return {};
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

    const fp::Hash256 k1 = firstKey(run);
    // Where the compiler looks for a header, in order: for quoted includes the
    // including file's folder comes first (the sources' folders here), then the
    // command line's folders. A dependency found later in this list is
    // recorded with its name, so a new file of that name in an earlier folder
    // (a shadowing header) makes the cached result unusable.
    std::vector<std::string> searchDirs;
    if (run.direct && run.deps != CachedRun::Deps::None) {
        for (const auto& in : run.inputs) {
            std::string dir = fp::normalizePath(platform::toUtf8(platform::fromUtf8(in).parent_path()));
            if (dir.empty()) dir = ".";
            if (!std::ranges::contains(searchDirs, dir)) searchDirs.push_back(std::move(dir));
        }
        for (auto& d : cache::includeSearchDirs(argv)) searchDirs.push_back(std::move(d));
    }

    // Lookup.
    std::optional<fp::Hash256> hitKey;
    std::optional<cache::ActionResult> hit;
    std::optional<Fetched> fetched;
    auto tryKey = [&](const fp::Hash256& k) {
        auto r = store.getAction(k);
        if (!r || r->exitCode != 0) return false;
        auto f = fetch(store, *r);
        if (!f) return false;
        hitKey = k;
        hit = std::move(r);
        fetched = std::move(f);
        return true;
    };
    if (run.direct) {
        for (const auto& set : store.getManifest(k1))
            if (auto k2 = secondKey(k1, set, searchDirs); k2 && tryKey(*k2)) break;
    } else {
        (void)tryKey(k1);
    }

    if (hit) {
        // The sampling verifier (Doc 7 §7.5): now and then, run the action
        // anyway and compare.
        static thread_local std::mt19937_64 rng{std::random_device{}()};
        const double rate = verifyRate();
        if (rate > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < rate) {
            auto code = runPlain();
            if (!code || *code != 0) return code;
            for (std::size_t i = 0; i < hit->outputs.size(); ++i) {
                auto now = platform::readFile(platform::fromUtf8(hit->outputs[i].path));
                if (!now || !outputsEquivalent(*now, fetched->contents[i])) {
                    diag::warn("cache: verification mismatch for {} (the cached copy differs from a fresh build; "
                               "please report this with both files)",
                               hit->outputs[i].path);
                    appendLog(run.log, 'V', run);
                    return 0;
                }
            }
            appendLog(run.log, 'H', run);
            return 0;
        }
        if (auto r = restore(*hit, *fetched, run); !r) return std::unexpected(r.error());
        diag::write(diag::Stream::Out, fetched->stdoutText);
        appendLog(run.log, 'H', run);
        return 0;
    }

    // Miss: run, then store what it produced.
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
    for (const auto& out : run.outputs) {
        auto content = platform::readFile(platform::fromUtf8(out));
        if (!content) return noStore("an output is missing");
        auto digest = store.putBlob(*content);
        if (!digest) return noStore(digest.error().message);
        result.outputs.push_back({out, *digest, content->size(), isExecutable(platform::fromUtf8(out))});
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
        }
        std::ranges::sort(deps);
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        // File clocks can be coarse (a few ms): treat anything written just
        // before the compile started as possibly written during it.
        const auto recent = start - std::chrono::milliseconds(100);
        for (auto& d : deps) {
            if (std::ranges::contains(run.inputs, d)) continue;  // already in K1
            // A header edited while the compiler ran may not match the object.
            std::error_code ec;
            const auto mtime = fs::last_write_time(platform::fromUtf8(d), ec);
            if (ec) return noStore("a dependency disappeared");
            if (mtime >= recent) return noStore("a dependency changed during the compile");
            set.push_back(cache::describeDep(std::move(d), searchDirs));
        }
        auto k2 = secondKey(k1, set, searchDirs);
        if (!k2) return noStore("dependencies changed");
        key = *k2;
    }
    if (auto w = store.putAction(key, result); !w) return noStore(w.error().message);
    if (run.direct)
        if (auto w = store.addToManifest(k1, set); !w) return noStore(w.error().message);
    appendLog(run.log, 'S', run);
    return 0;
}

}  // namespace cmakeplus::exec
