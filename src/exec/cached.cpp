// `wind __cache`: runs one action through Windhover's own cache (Doc 7 §7.12).
#include "cache_step.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/exec/helpers.hpp>
#include <windhover/exec/objects.hpp>
#include <windhover/platform/channel.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <random>
#include <system_error>

namespace windhover::exec {

namespace fs = std::filesystem;

using namespace detail;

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
// remote hits by default; WINDHOVER_CACHE_VERIFY=<rate> sets both.
double verifyRate(bool remoteHit) {
    if (auto v = platform::getEnv("WINDHOVER_CACHE_VERIFY")) {
        try {
            return std::clamp(std::stod(*v), 0.0, 1.0);
        } catch (...) {
        }
    }
    return remoteHit ? 0.05 : 0.01;
}

// Outputs that are valid but not byte-reproducible: never verified.
bool reproducible(const CachedRun& run) {
#ifdef __APPLE__
    // Apple's linker writes the objects' absolute paths into the program, so one linked in another folder differs.
    if (run.portable && !run.direct && std::ranges::any_of(run.outputs, [](const std::string& o) {
            const auto ext = platform::fromUtf8(o).extension();
            return ext.empty() || ext == ".dylib" || ext == ".so";
        }))
        return false;
#endif
    return std::ranges::none_of(run.outputs, [](const std::string& o) { return o.ends_with(".gch") || o.ends_with(".pch") || o.ends_with(".gcm"); });
}

// Whether an earlier search folder holds a file of the header's name.
bool shadowed(const cache::DepEntry& d, const std::vector<std::string>& searchDirs, FileFacts& files) {
    for (int j = 0; j < d.searchIndex && j < static_cast<int>(searchDirs.size()); ++j)
        if (files.exists(searchDirs[static_cast<std::size_t>(j)] + "/" + d.relName)) return true;
    return false;
}

}  // namespace

std::optional<fp::Hash256> detail::secondKey(const fp::Hash256& k1, const cache::DepSet& set,
                                     const std::vector<std::string>& searchDirs, const RootMap& map, FileFacts& files) {
    fp::Hasher h;
    h.field("k1", k1);
    for (const auto& d : set) {
        if (shadowed(d, searchDirs, files)) return std::nullopt;
        const auto c = files.hash(map.toLocal(d.path));
        if (!c) return std::nullopt;
        h.field("dep", d.path);
        h.field("content", *c);
    }
    return h.finish();
}

namespace {

// A result may only write this action's own outputs (a remote, or a damaged
// local entry, must not name other paths). `withPch`: see Hit::withPch.
bool outputsMatch(const cache::ActionResult& r, const CachedRun& run, bool withPch) {
    const bool objectOnly = !withPch && sharesPchObject(run) && std::ranges::none_of(r.outputs, [](const auto& o) { return isPch(o.path); });
    const auto wanted = std::ranges::count_if(run.outputs, [&](const std::string& o) { return !objectOnly || !isPch(o); });
    if (r.outputs.empty() || r.outputs.size() != static_cast<std::size_t>(wanted)) return false;
    for (const auto& o : r.outputs)
        if (!std::ranges::contains(run.outputs, o.path)) return false;
    return true;
}

// Entries of a precompiled header that names files by absolute path also depend
// on the folder. (GCC's name none with portable keys: see `travels`.)
fp::Hash256 storeKey(const fp::Hash256& k, const CachedRun& run, const RootMap& map) {
    if (!run.pch || map.root.empty()) return k;
    fp::Hasher h;
    h.field("local", k);
    h.field("root", map.root);
    return h.finish();
}

// Whether other folders can use what a step wrote.
bool travels(const std::vector<std::string>& contents, const RootMap& map) {
    return !map.root.empty() && std::ranges::none_of(contents, [&](const std::string& c) { return c.contains(map.root); });
}

// Precompiled headers go to a remote packed as in the local store: they are large.
constexpr std::string_view kPacked = ".packed";

bool isObject(std::string_view path) { return path.ends_with(".obj"); }

// The folder of the precompiled header that a step uses or makes, or empty.
std::string pchDirOf(const CachedRun& run) {
    for (const auto* files : {&run.inputs, &run.outputs})
        for (const auto& f : *files)
            if (f.ends_with(".pch")) return fp::joinPath(platform::toUtf8(fs::current_path()), f.substr(0, f.find_last_of('/')));
    return {};
}

// What the disk gets instead of an object from the cache or from cl.
std::string localized(std::string content, const std::string& path, const CachedRun& run) {
    auto local = localObject(content, platform::toUtf8(fs::current_path()), path, pchDirOf(run));
    return local ? std::move(*local) : std::move(content);
}

std::uint32_t signatureOf(const fp::Hash256& key) { return static_cast<std::uint32_t>(std::stoul(key.hex().substr(0, 8), nullptr, 16)) | 1; }

// A hit as it is in this folder. (The digests then speak for the files, too.)
void localize(Hit& h, const CachedRun& run, const RootMap& map) {
    if (!localizesObjects(run)) return;
    h.stdoutText = map.outputToLocal(h.stdoutText);
    for (std::size_t i = 0; i < h.contents.size(); ++i)
        if (isObject(h.result.outputs[i].path) && h.contents[i]) {
            h.contents[i] = localized(std::move(*h.contents[i]), h.result.outputs[i].path, run);
            h.result.outputs[i].digest = fp::hashBytes(*h.contents[i]);
        }
}

// Precompiled headers that a placeholder can stand for. (Not modules: what
// imports one may read it without naming it as an input.)
bool mayWait(std::string_view path) { return path.ends_with(".gch") || path.ends_with(".pch"); }

constexpr std::string_view kPlaceholderHeader = "windhover-pch-placeholder 1\n";

constexpr std::string_view kPchKeyHeader = "windhover-pch-key 1\n";

std::string pchKeyText(const fp::Hash256& key, const platform::FileStat& st) {
    return std::format("{}{} {} {}\n", kPchKeyHeader, key.hex(), st.size, st.mtimeNs);
}

// The key in `<path>.key` if it speaks for the file as it is now.
std::optional<fp::Hash256> readPchKey(const std::string& path) {
    const auto text = platform::readFile(platform::fromUtf8(path + ".key"));
    if (!text || !text->starts_with(kPchKeyHeader)) return std::nullopt;
    const auto key = fp::Hash256::fromHex(std::string_view(*text).substr(kPchKeyHeader.size(), 64));
    const auto st = platform::statFile(platform::fromUtf8(path));
    if (!key || !st.exists || *text != pchKeyText(*key, st)) return std::nullopt;
    return key;
}

// __DATE__, __TIME__ and __TIMESTAMP__ change the output without changing
// any input. (Searched by the rarer letters: headers are full of '_'.)
bool usesBuildTime(std::string_view text) {
    for (const std::string_view rest : {"DATE__", "TIME__", "TIMESTAMP__"})
        for (auto at = text.find(rest); at != std::string_view::npos; at = text.find(rest, at + 1))
            if (at >= 2 && text[at - 1] == '_' && text[at - 2] == '_') return true;
    return false;
}

std::optional<Hit> tryLocalKey(cache::Store& store, const fp::Hash256& k, const CachedRun& run, const RootMap& map, bool withPch) {
    auto r = store.getAction(storeKey(k, run, map));
    if (!r && run.pch) r = store.getAction(k);
    if (!r || r->exitCode != 0 || !outputsMatch(*r, run, withPch)) return std::nullopt;
    Hit h{k, std::move(*r), {}, {}};
    h.withPch = withPch;
    for (const auto& o : h.result.outputs) {
        // An output that restore() would replace is compared with it first: one of
        // another size is a different one, and only linkerWouldMiss looks at it.
        const auto old = std::ranges::contains(run.preserve, o.path) ? platform::statFile(platform::fromUtf8(o.path)) : platform::FileStat{};
        const bool compared = old.exists && (old.size == o.size || run.deps == CachedRun::Deps::Msvc);
        if (!o.content && o.path != run.depfile && !compared && !(localizesObjects(run) && isObject(o.path))) {
            if (!store.hasBlob(o.digest)) return std::nullopt;
            h.contents.emplace_back();
            continue;
        }
        auto c = store.contentOf(o);
        if (!c) return std::nullopt;
        h.contents.push_back(std::move(*c));
    }
    if (h.result.stdoutDigest) {
        auto c = store.getBlob(*h.result.stdoutDigest);
        if (!c) return std::nullopt;
        h.stdoutText = std::move(*c);
    }
    localize(h, run, map);
    return h;
}

// Downloads a remote result into the local store.
std::optional<Hit> pullRemote(cache::Remote& remote, cache::Store& store, const fp::Hash256& key, const CachedRun& run, const RootMap& map) {
    auto rr = remote.getAction(key);
    if (!rr || rr->exitCode != 0) return std::nullopt;
    Hit h{key, {}, {}, {}};
    h.remote = true;
    h.withPch = !run.pch;
    for (const auto& o : rr->outputs) h.result.outputs.push_back({o.path, {}, 0, false, std::nullopt});
    if (!outputsMatch(h.result, run, h.withPch)) return std::nullopt;
    h.result.outputs.clear();
    for (const auto& o : rr->outputs) {
        auto c = remote.contentOf(o);
        if (!c) return std::nullopt;
        auto stored = store.putOutput(o.path, *c, o.executable);
        if (!stored) return std::nullopt;
        h.downloaded += c->size();
        h.result.outputs.push_back(std::move(*stored));
        h.contents.push_back(std::move(*c));
    }
    if (rr->stdoutDigest) {
        auto c = remote.getBlob(*rr->stdoutDigest);
        if (!c) return std::nullopt;
        auto d = store.putBlob(*c);
        if (!d) return std::nullopt;
        h.downloaded += c->size();
        h.result.stdoutDigest = *d;
        h.stdoutText = std::move(*c);
    }
    (void)store.putAction(key, h.result);
    localize(h, run, map);
    return h;
}

// Whether the restore phase of this build already asked the remote for K1.
bool knownRemoteMiss(const CachedRun& run, const fp::Hash256& k1) {
    if (run.log.empty()) return false;
    const auto text = platform::readFile(remoteMissesFile(run.log));
    return text && text->find(k1.hex()) != std::string::npos;
}

}  // namespace

namespace detail {

bool isPch(std::string_view path) { return path.ends_with(".gch") || path.ends_with(".pch") || path.ends_with(".pcm") || path.ends_with(".gcm"); }

bool pchKeyedByContent(const CachedRun& run) {
    return run.pch && run.deps == CachedRun::Deps::Msvc && !(run.portable && std::ranges::any_of(run.outputs, isPch));
}

std::string RootMap::outputToPortable(std::string_view s) const {
    if (root.empty()) return std::string(s);
    const auto comparable = [](std::string_view x) {
        std::string c = fp::asciiLower(x);
        std::ranges::replace(c, '\\', '/');
        return c;
    };
    const std::string text = comparable(s), from = comparable(root) + "/";
    std::string out;
    std::size_t pos = 0;
    for (std::size_t at; (at = text.find(from, pos)) != std::string::npos; pos = at + from.size() - 1) {
        out += s.substr(pos, at - pos);
        out += "$SRC";
    }
    out += s.substr(pos);
    return out;
}

std::string RootMap::outputToLocal(std::string_view s) const {
    std::string native = root;
    std::ranges::replace(native, '/', '\\');
    return root.empty() ? std::string(s) : fp::mapRoot(s, "$SRC", native);
}

bool isOwnWrapper(std::string_view path, std::string_view content) {
    const auto name = path.substr(path.find_last_of('/') + 1);
    return (name.starts_with("windhover_pch.") || name.starts_with("unity_")) && content.starts_with("// Generated by windhover");
}

fp::Hash256 FileFacts::hashOf(const std::string& path, std::string_view content) const {
    if (!root_.empty() && isOwnWrapper(path, content))
        return fp::hashBytes(fp::mapRoot(content, root_, "$SRC"));
    return fp::hashBytes(content);
}

std::optional<fp::Hash256> FileFacts::hash(const std::string& path) {
    Shard& s = shardOf(path);
    {
        std::lock_guard lock(s.mutex);
        if (auto it = s.hashes.find(path); it != s.hashes.end()) return it->second;
    }
    std::optional<fp::Hash256> h;
    if (isPch(path)) h = readPchKey(path);
    if (!h)
        if (auto c = platform::readFile(platform::fromUtf8(path))) h = hashOf(path, *c);
    std::lock_guard lock(s.mutex);
    return s.hashes.try_emplace(path, h).first->second;
}

bool FileFacts::exists(const std::string& path) {
    Shard& s = shardOf(path);
    {
        std::lock_guard lock(s.mutex);
        if (auto it = s.exists.find(path); it != s.exists.end()) return it->second;
    }
    const bool e = platform::statFile(platform::fromUtf8(path)).exists;
    std::lock_guard lock(s.mutex);
    return s.exists.try_emplace(path, e).first->second;
}

void FileFacts::set(const std::string& path, const fp::Hash256& h) {
    Shard& s = shardOf(path);
    std::lock_guard lock(s.mutex);
    s.hashes[path] = h;
    s.exists[path] = true;
}

void FileFacts::setContent(const std::string& path, std::string_view content) { set(path, hashOf(path, content)); }

RootMap rootMapFor(bool portable) {
    RootMap map;
    std::error_code ec;
    if (portable) map.root = fp::normalizePath(platform::toUtf8(fs::current_path(ec)));
    return map;
}

// The verifier's "rule class": the tool and the kind of output, e.g.
// "g++ -> .o". A verification mismatch turns caching off for the class.
std::string ruleClass(const CachedRun& run, const std::vector<std::string>& argv) {
    std::string tool = platform::toUtf8(platform::fromUtf8(argv.front()).filename());
    // MSVC's precompiled headers come with an object, but are never verified:
    // what is wrong with a compile must not take them out of the cache.
    const auto pch = std::ranges::find_if(run.outputs, isPch);
    const auto out = pch != run.outputs.end() ? pch : run.outputs.begin();
    std::string ext = out == run.outputs.end() ? std::string() : platform::toUtf8(platform::fromUtf8(*out).extension());
    return std::format("{} -> {}", tool, ext.empty() ? std::string("(no extension)") : ext);
}

// K1 (Doc 7 §7.2): schema, the action identity (tool fingerprint, argv,
// environment, paths, working folder) and the content of declared inputs.
fp::Hash256 firstKey(const CachedRun& r, FileFacts& files) {
    fp::Hasher h;
    h.field("schema", cache::kSchema);
    h.field("identity", r.identity);
    for (const auto& m : r.made) h.field("made", m);
    // A link's many objects are read on several threads.
    platform::forEachRange(r.inputs.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) (void)files.hash(r.inputs[i]);
    }, 64);
    for (const auto& in : r.inputs) {
        h.field("in", in);
        if (auto c = files.hash(in)) h.field("content", *c);
        else h.field("missing", in);
    }
    return h.finish();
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

std::optional<Hit> lookupLocal(cache::Store& store, const fp::Hash256& k1, const CachedRun& run,
                               const std::vector<std::string>& searchDirs, const RootMap& map, FileFacts& files, bool withPch) {
    if (!run.direct) return tryLocalKey(store, k1, run, map, withPch);
    for (const auto& set : store.getManifest(k1))
        if (auto k2 = secondKey(k1, set, searchDirs, map, files))
            if (auto h = tryLocalKey(store, *k2, run, map, withPch)) return h;
    return std::nullopt;
}

static std::optional<std::vector<cache::DepSet>> remoteManifest(cache::Remote& remote, const fp::Hash256& k1) {
    auto mr = remote.getAction(cache::manifestKey(k1));
    if (!mr || mr->outputs.size() != 1) return std::nullopt;
    auto text = remote.contentOf(mr->outputs.front());
    return text ? cache::decodeManifest(*text) : std::nullopt;
}

std::optional<Hit> lookupRemote(cache::Remote& remote, cache::Store& store, const fp::Hash256& k1, const CachedRun& run,
                                const std::vector<std::string>& searchDirs, const RootMap& map, FileFacts& files) {
    if (!run.direct) return pullRemote(remote, store, k1, run, map);
    auto sets = remoteManifest(remote, k1);
    if (!sets) return std::nullopt;
    for (const auto& set : *sets)
        if (auto k2 = secondKey(k1, set, searchDirs, map, files))
            if (auto h = pullRemote(remote, store, *k2, run, map)) {
                (void)store.addToManifest(k1, set);
                return h;
            }
    return std::nullopt;
}

bool loadContents(cache::Store& store, Hit& hit) {
    for (std::size_t i = 0; i < hit.contents.size(); ++i)
        if (!hit.contents[i] && !(hit.contents[i] = store.contentOf(hit.result.outputs[i]))) return false;
    return true;
}

bool linkerWouldMiss(const Hit& hit, const CachedRun& run) {
    if (run.deps != CachedRun::Deps::Msvc) return false;
    for (std::size_t i = 0; i < hit.result.outputs.size(); ++i) {
        const auto& path = hit.result.outputs[i].path;
        if (!std::ranges::contains(run.preserve, path)) continue;
        if (!hit.contents[i]) continue;  // there was none
        const auto old = platform::readFile(platform::fromUtf8(path));
        if (old && sameCoffTimestamp(*old, *hit.contents[i]) && !outputsEquivalent(*old, *hit.contents[i])) return true;
    }
    return false;
}

Result<void> restore(cache::Store& store, const Hit& hit, const CachedRun& run, const RootMap& map, bool withDepfile) {
    for (std::size_t i = 0; i < hit.result.outputs.size(); ++i) {
        const auto& o = hit.result.outputs[i];
        const fs::path p = platform::fromUtf8(o.path);
        // A depfile names this checkout's files again.
        const bool isDepfile = o.path == run.depfile;
        if (isDepfile && !withDepfile) continue;
        if (!hit.withPch && mayWait(o.path)) continue;
        if (!hit.contents[i]) {
            // Not renamed over the old one: ext4 then starts writing to the disk at once.
            std::error_code ec;
            fs::remove(p, ec);
            if (!store.writeBlob(o.digest, p, o.executable)) return diag::fail("", std::format("cannot restore {}", o.path));
            continue;
        }
        // An equivalent file already in place keeps its mtime (early cutoff).
        if (std::ranges::contains(run.preserve, o.path))
            if (auto old = platform::readFile(p); old && outputsEquivalent(*old, *hit.contents[i])) continue;
        const auto w = isDepfile ? platform::atomicWriteUnflushed(p, map.toLocal(*hit.contents[i]))
                                 : platform::atomicWriteUnflushed(p, *hit.contents[i], o.executable);
        if (!w) return w;
    }
    if (!hit.withPch) return writePlaceholders(run, hit.key, map, hit.result);
    if (run.pch) writePchKeys(run, hit.key, hit.result);
    return {};
}

Result<platform::ProcessResult> runCommand(const CachedRun& run, const std::vector<std::string>& argv,
                                           const CommandContext& ctx, std::map<std::string, std::string>* portable) {
    const auto before = snapshot(run.preserve);
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(argv.front());
    spec.args.assign(argv.begin() + 1, argv.end());
    spec.captureOutput = true;
    spec.env = ctx.env;
    spec.stableAddresses = ctx.stableAddresses;
    auto r = platform::runProcess(spec);
    if (r && r->exitCode == 0 && run.dwoLink)
        for (const auto& out : run.outputs) {
            if (!out.ends_with(".dwo")) continue;
            const fs::path object = platform::fromUtf8(run.outputs.front()), dwo = platform::fromUtf8(out);
            std::error_code ec;
            fs::remove(dwo, ec);
            fs::create_hard_link(object, dwo, ec);
            if (ec) fs::copy_file(object, dwo, ec);  // no hard links there
            if (ec) return diag::fail("", std::format("cannot write {}: {}", out, ec.message()));
        }
    if (r && r->exitCode == 0 && localizesObjects(run)) {
        std::optional<fp::Hash256> pch;
        for (const auto& in : run.inputs)
            if (in.ends_with(".pch")) pch = readPchKey(in);
        for (const auto& out : run.outputs) {
            if (!isObject(out)) continue;
            auto object = platform::readFile(platform::fromUtf8(out));
            if (!object) return diag::fail("", std::format("cannot read {}", out));
            const std::string made = *object;
            if (pch) signObject(*object, signatureOf(*pch));
            const std::string local = localized(*object, out, run);
            if (local != made)
                if (auto w = platform::atomicWriteUnflushed(platform::fromUtf8(out), local); !w) return std::unexpected(w.error());
            if (portable) (*portable)[out] = std::move(*object);
        }
    }
    if (r && r->exitCode == 0) restoreMtimes(before);
    if (r && run.portable && !r->output.empty())
        // "out/debug/pch/app/../../../../src/a.h:3: warning": the wrapper names headers that way.
        for (const auto* files : {&run.inputs, &run.outputs})
            for (const auto& f : *files) {
                if (!f.ends_with(".gch")) continue;
                std::string way = f.substr(0, f.find_last_of('/') + 1);
                const auto depth = std::ranges::count(way, '/');
                for (std::ptrdiff_t i = 0; i < depth; ++i) way += "../";
                for (std::size_t at = 0; (at = r->output.find(way, at)) != std::string::npos;) r->output.erase(at, way.size());
            }
    return r;
}

bool shouldVerify(const CachedRun& run, bool remoteHit) {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    const double rate = reproducible(run) ? verifyRate(remoteHit) : 0.0;
    return rate > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < rate;
}

Result<Verified> verifyHit(cache::Store& store, const Hit& hit, const CachedRun& run, const std::vector<std::string>& argv,
                           const RootMap& map, const CommandContext& ctx, platform::ProcessResult& ran) {
    auto r = runCommand(run, argv, ctx);
    if (!r) return std::unexpected(r.error());
    ran = std::move(*r);
    if (ran.exitCode != 0) return Verified::CommandFailed;
    const auto& outputs = hit.result.outputs;
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        auto now = platform::readFile(platform::fromUtf8(outputs[i].path));
        if (now && outputs[i].path == run.depfile) now = map.toPortable(*now);
        if (now && outputsEquivalent(*now, *hit.contents[i])) continue;
        // One made in another folder names that one in its debug info.
        if (now && localizesObjects(run) && sameCode(*now, *hit.contents[i])) continue;
        const std::string rule = ruleClass(run, argv);
        if (auto q = store.quarantine(rule, outputs[i].path, *hit.contents[i], now.value_or("")); !q)
            diag::debug("{}", q.error().message);
        diag::warn("cache: verification mismatch for {}: the cached copy differs from a fresh build. "
                   "Caching is now off for {} steps; `wind cache` shows where both copies are kept "
                   "(please report this with them), `wind cache clear` turns it back on.",
                   outputs[i].path, rule);
        return Verified::Different;
    }
    // Equivalent is not always equal (MSVC stamps objects without /Brepro):
    // put the cached bytes back, mtime unchanged, so later steps' keys match
    // what a plain hit would give.
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        const fs::path p = platform::fromUtf8(outputs[i].path);
        if (outputs[i].path == run.depfile) continue;  // compared in portable form above
        const auto st = platform::statFile(p);
        if (auto now = platform::readFile(p); now && *now == *hit.contents[i]) continue;
        if (auto w = platform::atomicWriteUnflushed(p, *hit.contents[i], outputs[i].executable); !w)
            return std::unexpected(w.error());
        if (st.exists) (void)platform::setMtime(p, st.mtimeNs);
    }
    return Verified::Same;
}

void writePchKeys(const CachedRun& run, const fp::Hash256& key, const cache::ActionResult& result) {
    const auto write = [](const std::string& path, const fp::Hash256& k) {
        const auto st = platform::statFile(platform::fromUtf8(path));
        if (isPch(path) && st.exists) (void)platform::atomicWriteUnflushed(platform::fromUtf8(path + ".key"), pchKeyText(k, st));
    };
    if (pchKeyedByContent(run))
        for (const auto& out : result.outputs) write(out.path, out.digest);
    else
        for (const auto& out : run.outputs) write(out, key);  // `result` can be empty, see writePlaceholders
}

Result<void> writePlaceholders(const CachedRun& run, const fp::Hash256& key, const RootMap& map, const cache::ActionResult& result) {
    std::string text = std::format("{}{} {}\n", kPlaceholderHeader, storeKey(key, run, map).hex(), key.hex());
    for (const auto& in : run.inputs)  // the one it adds to is read with it
        if (mayWait(in)) text += in + "\n";
    for (const auto& out : run.outputs)
        if (mayWait(out))
            if (auto w = platform::atomicWriteUnflushed(platform::fromUtf8(out), text); !w) return w;
    writePchKeys(run, key, result);
    return {};
}

bool setPchMtime(const std::string& path, std::int64_t mtime) {
    const auto key = readPchKey(path);
    const fs::path p = platform::fromUtf8(path);
    if (!platform::setMtime(p, mtime)) return false;
    if (key) (void)platform::atomicWriteUnflushed(platform::fromUtf8(path + ".key"), pchKeyText(*key, platform::statFile(p)));
    return true;
}

bool isPlaceholder(const std::string& path) {
    if (!mayWait(path)) return false;
    std::ifstream in(platform::fromUtf8(path), std::ios::binary);
    std::string head(kPlaceholderHeader.size(), '\0');
    return in.read(head.data(), static_cast<std::streamsize>(head.size())) && head == kPlaceholderHeader;
}

// The result of a precompiled header's step that has `path`: made in this folder
// (`here`) or, if it names no folder, in any (`anywhere`).
static std::optional<cache::ActionResult> findPch(cache::Store& store, cache::Remote* remote, const fp::Hash256& here,
                                                  const fp::Hash256& anywhere, const std::string& path) {
    const auto has = [&](const std::optional<cache::ActionResult>& r) {
        return r && std::ranges::any_of(r->outputs, [&](const auto& o) { return o.path == path && (o.content || store.hasBlob(o.digest)); });
    };
    for (const auto& k : {here, anywhere})
        if (auto r = store.getAction(k); has(r)) return r;
    if (!remote) return std::nullopt;
    const auto rr = remote->getAction(anywhere);
    if (!rr || rr->outputs.size() != 1 || rr->outputs.front().path != path + std::string(kPacked)) return std::nullopt;
    const auto packed = remote->contentOf(rr->outputs.front());
    const auto content = packed ? cache::decodeBlob(*packed) : std::nullopt;
    if (!content) return std::nullopt;
    auto o = store.putOutput(path, *content, false);
    if (!o) return std::nullopt;
    cache::ActionResult r;
    r.outputs.push_back(std::move(*o));
    (void)store.putAction(anywhere, r);
    return r;
}

bool fillPlaceholder(cache::Store& store, const std::string& path, cache::Remote* remote) {
    if (!isPlaceholder(path)) return true;
    const fs::path p = platform::fromUtf8(path);
    const auto st = platform::statFile(p);  // first: another process may be filling it
    const auto text = platform::readFile(p);
    if (!text || !text->starts_with(kPlaceholderHeader)) return text.has_value();  // filled meanwhile
    std::string_view rest = std::string_view(*text).substr(kPlaceholderHeader.size());
    const auto line = [&] {
        const auto nl = rest.find('\n');
        const auto l = rest.substr(0, nl);
        rest.remove_prefix(nl == std::string_view::npos ? rest.size() : nl + 1);
        return std::string(l);
    };
    const std::string keys = line();
    const auto here = fp::Hash256::fromHex(std::string_view(keys).substr(0, 64));
    const auto anywhere = keys.size() > 65 ? fp::Hash256::fromHex(std::string_view(keys).substr(65)) : here;
    const auto facts = readPchKey(path);
    if (!here || !anywhere || !facts) return false;
    while (!rest.empty())
        if (!fillPlaceholder(store, line(), remote)) return false;
    const auto r = findPch(store, remote, *here, *anywhere, path);
    if (!r) return false;
    for (const auto& o : r->outputs) {
        if (o.path != path) continue;
        // With the mtime it had: Ninja must not run what was built with it. (Another
        // process may be reading a copy it put there itself; Windows then refuses ours.)
        if (!store.writeBlob(o.digest, p, o.executable)) return !isPlaceholder(path);
        (void)platform::setMtime(p, st.mtimeNs);
        (void)platform::atomicWriteUnflushed(platform::fromUtf8(path + ".key"), pchKeyText(*facts, platform::statFile(p)));
        return true;
    }
    return false;
}

fs::path remoteMissesFile(const std::string& log) { return platform::fromUtf8(log).parent_path() / "remote-misses.txt"; }

bool remoteRecentlyDown(const fs::path& root) {
    std::error_code ec;
    const auto t = fs::last_write_time(root / "remote-down", ec);
    return !ec && fs::file_time_type::clock::now() - t < std::chrono::seconds(60);
}

void markRemoteDown(const fs::path& root, const std::string& error) {
    diag::debug("cache: remote failed: {}", error);
    (void)platform::atomicWrite(root / "remote-down", error + "\n");
}

std::optional<std::pair<fp::Hash256, cache::DepSet>> knownPchKey(cache::Store& store, cache::Remote* remote, const fp::Hash256& k1, const CachedRun& run,
                                       const std::vector<std::string>& searchDirs, const RootMap& map, FileFacts& files) {
    for (const auto& set : store.getManifest(k1))
        if (auto k2 = secondKey(k1, set, searchDirs, map, files); k2 && store.getAction(*k2)) return std::pair(*k2, set);
    if (!remote || run.remote.empty()) return std::nullopt;
    auto sets = remoteManifest(*remote, k1);
    if (!sets) return std::nullopt;
    for (const auto& set : *sets)
        if (auto k2 = secondKey(k1, set, searchDirs, map, files); k2 && remote->getAction(*k2)) return std::pair(*k2, set);
    return std::nullopt;
}

bool upload(cache::Remote* remote, const fp::Hash256& key, const cache::ActionResult& result, const std::vector<std::string>& contents,
            const std::string& output) {
    if (!remote || !remote->writable() || remote->failed()) return false;
    cache::RemoteResult rr;
    for (std::size_t i = 0; i < result.outputs.size(); ++i) {
        auto f = remote->putFile(result.outputs[i].path, contents[i], result.outputs[i].executable);
        if (!f) return false;
        rr.outputs.push_back(std::move(*f));
    }
    if (!output.empty()) {
        const auto d = remote->putBlob(output);
        if (!d) return false;
        rr.stdoutDigest = *d;
    }
    return remote->putAction(key, rr);
}

Result<char> runAndStore(cache::Store& store, cache::Remote* remote, const fp::Hash256& k1, const CachedRun& run,
                         const std::vector<std::string>& argv, const std::vector<std::string>& searchDirs, const RootMap& map,
                         const CommandContext& ctx, platform::ProcessResult& ran) {
#ifdef _WIN32
    waitForNewSecond(run.outputs);
#endif
    // File clocks can be coarse (a few ms): treat anything written just
    // before the compile started as possibly written during it.
    const auto recent = fs::file_time_type::clock::now() - std::chrono::milliseconds(100);
    // The first compile of a file has nothing to compare with, and is a little slower in halves.
    const bool again = !run.outputs.empty() && platform::statFile(platform::fromUtf8(run.outputs.front())).exists;
    const auto halves = again || (remote && !remote->failed()) ? splitCompile(run, argv) : std::nullopt;
    bool skipped = false;
    std::map<std::string, std::string> portable;
    auto pr = halves ? runSplit(store, remote, run, *halves, ctx, skipped) : runCommand(run, argv, ctx, &portable);
    if (!pr) return std::unexpected(pr.error());
    ran = std::move(*pr);
    if (ran.exitCode != 0) return 'F';  // failed actions are never stored (Doc 7 §7.5)

    auto noStore = [&](std::string_view why) {
        diag::debug("cache: not storing {}: {}", run.outputs.empty() ? "-" : run.outputs.front(), why);
        return 'M';
    };

    // What the compiler read, looked at again now that it is done.
    fp::Hash256 key = k1;
    cache::DepSet set;
    if (run.direct) {
        FileFacts after(map.root);
        std::vector<std::string> deps;
        if (run.deps == CachedRun::Deps::Gcc && !run.depfile.empty()) {
            auto text = platform::readFile(platform::fromUtf8(run.depfile));
            if (!text) return noStore("no depfile");
            deps = cache::parseDepfile(*text);
            if (!map.root.empty())  // out/<config>/pch/<name>/../../../../src/a.h
                for (auto& d : deps) d = fp::normalizePath(d);
        } else if (run.deps == CachedRun::Deps::Msvc) {
            deps = cache::parseShowIncludes(ran.output, run.depsPrefix);
            // /FC prints absolute paths; inputs and search dirs are relative
            // to the build folder, and a shadowing check needs them to match.
            std::error_code hereEc;
            const std::string here = platform::toUtf8(fs::current_path(hereEc));
            if (!hereEc)
                for (auto& d : deps) d = fp::relativeTo(d, here, /*caseInsensitive=*/true);
        }
        std::ranges::sort(deps);
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        // Generated headers in the build folder were written by steps that
        // finished before this one started (Ninja orders them; E2101 catches
        // the rest), so a fresh mtime there is not an edit.
        std::error_code cwdEc;
        const std::string cwd = platform::toUtf8(fs::current_path(cwdEc));
        std::string buildDir;
        if (!run.log.empty() && !cwdEc)
            buildDir = fp::joinPath(cwd, platform::toUtf8(platform::fromUtf8(run.log).parent_path())) + '/';
        // A file edited while the compiler ran may not match the object.
        auto whyNot = [&](const std::string& f) -> std::string_view {
            std::error_code ec;
            const auto mtime = fs::last_write_time(platform::fromUtf8(f), ec);
            if (ec) return "a dependency disappeared";
            if (mtime >= recent && (buildDir.empty() || !fp::joinPath(cwd, f).starts_with(buildDir)))
                return "a dependency changed during the compile";
            if (isPch(f)) return {};
            const auto text = platform::readFile(platform::fromUtf8(f));
            if (!text) return "a dependency disappeared";
            if (usesBuildTime(*text)) return "it uses __DATE__, __TIME__ or __TIMESTAMP__";
            after.setContent(f, *text);
            return {};
        };
        for (const auto& in : run.inputs)
            if (const auto why = whyNot(in); !why.empty()) return noStore(why);
        if (firstKey(run, after) != k1) return noStore("a source changed during the compile");
        for (auto& d : deps) {
            if (std::ranges::contains(run.inputs, d)) continue;  // already in K1
            if (const auto why = whyNot(d); !why.empty()) return noStore(why);
            auto entries = cache::describeDep(d, searchDirs);
            for (std::size_t i = 0; i < entries.size(); ++i) {
                // Shadowed right after the compile: it was not found by this name.
                if (i > 0 && shadowed(entries[i], searchDirs, after)) continue;
                entries[i].path = map.toPortable(entries[i].path);
                set.push_back(std::move(entries[i]));
            }
        }
        auto k2 = secondKey(k1, set, searchDirs, map, after);
        if (!k2) return noStore("dependencies changed");
        key = *k2;
    }
    if (sharesPchObject(run)) {
        // One object for all folders: link.exe has read the one that was here,
        // and fails (LNK1236) when another one with the same times takes its place.
        const auto shared = store.getAction(key);
        for (auto& [path, object] : portable) {
            signObject(object, signatureOf(key));
            if (shared)
                for (const auto& o : shared->outputs)
                    if (o.path == path)
                        if (auto c = store.contentOf(o)) object = std::move(*c);
            if (auto w = platform::atomicWriteUnflushed(platform::fromUtf8(path), localized(object, path, run)); !w) return std::unexpected(w.error());
        }
    }

    cache::ActionResult result;
    std::vector<std::string> contents;
    for (const auto& out : run.outputs) {
        const fs::path p = platform::fromUtf8(out);
        auto content = platform::readFile(p);
        if (const auto object = portable.find(out); content && object != portable.end()) content = std::move(object->second);
        if (!content) return noStore("an output is missing");
        if (out == run.depfile) content = map.toPortable(*content);
        auto o = store.putOutput(out, *content, isExecutable(p));
        if (!o) return noStore(o.error().message);
        result.outputs.push_back(std::move(*o));
        contents.push_back(std::move(*content));
    }
    const std::string output = localizesObjects(run) ? map.outputToPortable(ran.output) : ran.output;
    if (!output.empty()) {
        auto d = store.putBlob(output);
        if (!d) return noStore(d.error().message);
        result.stdoutDigest = *d;
    }
    if (run.pch) writePchKeys(run, key, result);
    const bool anywhere = !run.pch || (run.deps != CachedRun::Deps::Msvc && travels(contents, map));
    if (auto w = store.putAction(anywhere ? key : storeKey(key, run, map), result); !w) return noStore(w.error().message);
    // Other folders cannot use a precompiled header that names this one, but
    // knowing its key they can look up the steps that use it (knownPchKey).
    if (sharesPchObject(run)) {
        for (std::size_t i = result.outputs.size(); i-- > 0;)
            if (isPch(result.outputs[i].path)) {
                result.outputs.erase(result.outputs.begin() + static_cast<std::ptrdiff_t>(i));
                contents.erase(contents.begin() + static_cast<std::ptrdiff_t>(i));
            }
        if (auto w = store.putAction(key, result); !w) return noStore(w.error().message);
    } else if (!anywhere && !map.root.empty()) {
        (void)store.putAction(key, {});
    }
    if (run.direct)
        if (auto w = store.addToManifest(k1, set); !w) return noStore(w.error().message);
    // Upload (CI, or [cache] mode = "read-write"): blobs, then the result,
    // then the manifest that leads to it.
    if (!remote || !remote->writable() || remote->failed() || (run.pch && map.root.empty())) return skipped ? 'I' : 'S';
    bool ok = false;
    if (run.pch && !sharesPchObject(run)) {
        // (Without its depfile: the manifest names what it reads.)
        const auto at = anywhere ? std::ranges::find_if(run.outputs, mayWait) : run.outputs.end();
        auto f = at != run.outputs.end()
                     ? remote->putFile(*at + std::string(kPacked), cache::encodeBlob(contents[static_cast<std::size_t>(at - run.outputs.begin())]), false)
                     : remote->putFile("windhover-pch-key", key.hex(), false);
        ok = f && remote->putAction(key, cache::RemoteResult{{std::move(*f)}, 0, {}});
    } else {
        ok = upload(remote, key, result, contents, output);
    }
    if (ok && run.direct) {
        auto f = remote->putFile("windhover-manifest", cache::encode(store.getManifest(k1)), false);
        ok = f && remote->putAction(cache::manifestKey(k1), cache::RemoteResult{{std::move(*f)}, 0, {}});
    }
    if (skipped) return 'I';
    return ok && anywhere ? 'U' : 'S';
}

}  // namespace detail

Result<int> runCached(const CachedRun& run, const std::vector<std::string>& argv) {
    if (argv.empty()) return diag::fail("", "__cache: no command given");
    const auto root = cache::defaultRoot();
    auto runPlain = [&]() -> Result<int> {
        auto r = runCommand(run, argv, {});
        if (!r) return std::unexpected(r.error());
        diag::write(diag::Stream::Out, r->output);
        return r->exitCode;
    };
    if (!root) {
        std::error_code ec;
        for (const auto& in : run.inputs)
            if (isPlaceholder(in)) fs::remove(platform::fromUtf8(in), ec);
        return runPlain();
    }
    cache::Store store(*root);
    // The restore phase fills the placeholders that a build needs. Should Ninja
    // run more than it expected: without the file the compiler reads the header itself.
    const auto fillInputs = [&] {
        std::error_code ec;
        for (const auto& in : run.inputs)
            if (!fillPlaceholder(store, in)) fs::remove(platform::fromUtf8(in), ec);
    };
    const std::string rule = ruleClass(run, argv);
    if (store.isQuarantined(rule)) {
        diag::debug("cache: {} is quarantined after a verification mismatch (see `wind cache`)", rule);
        appendLog(run.log, 'Q', run);
        fillInputs();
        return runPlain();
    }
    const RootMap map = rootMapFor(run.portable);  // ninja runs in the project root
    FileFacts files(map.root);
    const fp::Hash256 k1 = firstKey(run, files);
    const auto searchDirs = searchDirsFor(run, argv);

    // Lookup.
    std::optional<Hit> hit = lookupLocal(store, k1, run, searchDirs, map, files);

    // Remote (Doc 7 §7.10): consulted on a local miss; what it returns is
    // verified (SHA-256 per blob) and kept in the local store. Precompiled
    // headers are left to the restore phase.
    std::optional<cache::Remote> remote;
    if (!run.remote.empty()) {
        if (remoteRecentlyDown(*root)) appendLog(run.log, 'E', run);
        else remote.emplace(run.remote, platform::getEnv("WINDHOVER_CACHE_TOKEN").value_or(""), run.remoteWritable);
    }
    if (!hit && remote && !run.pch && !knownRemoteMiss(run, k1)) {
        hit = lookupRemote(*remote, store, k1, run, searchDirs, map, files);
        if (remote->failed()) {
            markRemoteDown(*root, remote->lastError());
            appendLog(run.log, 'E', run);
        }
    }

    if (hit && linkerWouldMiss(*hit, run)) hit.reset();
    // Other computers (helpers.hpp): one of them does it, or there is a place for
    // it here, held until this process ends.
    std::optional<platform::Channel> place;
    bool elsewhere = false;
    if (!hit && !run.outputs.empty())
        if (const auto address = platform::getEnv(kHelpersVariable); address && (place = platform::Channel::connect(*address))) {
            const auto answer = askForPlace(*place, run.outputs.front(), k1);
            if (answer == "stored") {
                hit = lookupLocal(store, k1, run, searchDirs, map, files);
                elsewhere = hit.has_value();
            }
        }
    if (hit) {
        if (shouldVerify(run, hit->remote || elsewhere) && loadContents(store, *hit)) {
            fillInputs();
            platform::ProcessResult ran;
            const auto v = verifyHit(store, *hit, run, argv, map, {}, ran);
            if (!v) return std::unexpected(v.error());
            diag::write(diag::Stream::Out, ran.output);
            if (*v == Verified::CommandFailed) return ran.exitCode;
            appendLog(run.log, *v == Verified::Same ? 'H' : 'V', run);
            return 0;
        }
        if (auto r = restore(store, *hit, run, map, /*withDepfile=*/true)) {
            diag::write(diag::Stream::Out, hit->stdoutText);
            appendLog(run.log, elsewhere ? 'N' : hit->remote ? 'R' : 'H', run);
            return 0;
        } else {
            diag::debug("cache: {}", r.error().message);
        }
    }

    // Miss: run, then store what it produced.
    fillInputs();
    platform::ProcessResult ran;
    const auto code = runAndStore(store, remote ? &*remote : nullptr, k1, run, argv, searchDirs, map, {}, ran);
    if (!code) return std::unexpected(code.error());
    diag::write(diag::Stream::Out, ran.output);
    if (remote && remote->failed() && !remoteRecentlyDown(*root)) {
        markRemoteDown(*root, remote->lastError());
        appendLog(run.log, 'E', run);
    }
    appendLog(run.log, *code, run);
    return ran.exitCode;
}

}  // namespace windhover::exec
