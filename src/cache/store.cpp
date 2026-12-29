#include <windhover/cache/cache.hpp>

#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <format>
#include <future>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <system_error>

#define ZSTD_STATIC_LINKING_ONLY  // ZSTD_decompressBound (vendored, statically linked)
#include <zstd.h>

namespace windhover::cache {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kActionHeader = "windhover-ac 2\n";
constexpr std::string_view kManifestHeader = "windhover-mf 1\n";
constexpr std::size_t kMaxDepSets = 8;

// Paths and names in the text formats are written as length-prefixed fields,
// so any byte (spaces, newlines) survives a round trip.
void putField(std::string& out, std::string_view s) {
    out += std::to_string(s.size());
    out += ':';
    out += s;
}

struct Reader {
    std::string_view s;
    std::size_t pos = 0;
    bool ok = true;

    std::string_view word() {
        const auto stop = s.find_first_of(" \n", pos);
        if (stop == std::string_view::npos) {
            ok = false;
            return {};
        }
        auto w = s.substr(pos, stop - pos);
        pos = stop + 1;
        return w;
    }
    std::string field() {
        const auto colon = s.find(':', pos);
        std::size_t n = 0;
        if (colon == std::string_view::npos ||
            std::from_chars(s.data() + pos, s.data() + colon, n).ec != std::errc() || colon + 1 + n > s.size()) {
            ok = false;
            return {};
        }
        std::string v(s.substr(colon + 1, n));
        pos = colon + 1 + n;
        if (pos < s.size() && (s[pos] == ' ' || s[pos] == '\n')) ++pos;
        return v;
    }
    template <class T>
    T number() {
        const auto w = word();
        T v{};
        if (std::from_chars(w.data(), w.data() + w.size(), v).ec != std::errc()) ok = false;
        return v;
    }
    std::optional<fp::Hash256> hash() {
        auto h = fp::Hash256::fromHex(word());
        if (!h) ok = false;
        return h;
    }
    [[nodiscard]] bool done() const { return pos >= s.size(); }
};

bool olderThan(const fs::path& p, fs::file_time_type cutoff) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    return !ec && t < cutoff;
}

}  // namespace

// ---------------------------------------------------------------- formats

std::string encode(const ActionResult& r) {
    std::string out(kActionHeader);
    out += std::format("exit {}\n", r.exitCode);
    if (r.stdoutDigest) out += std::format("stdout {}\n", r.stdoutDigest->hex());
    for (const auto& o : r.outputs) {
        out += std::format("out {} {} {} ", o.digest.hex(), o.size, o.executable ? 1 : 0);
        putField(out, o.path);
        out += '\n';
        if (o.content) {
            out += "data ";
            putField(out, encodeBlob(*o.content));
            out += '\n';
        }
    }
    return out;
}

std::optional<ActionResult> decodeActionResult(std::string_view text) {
    if (!text.starts_with(kActionHeader)) return std::nullopt;
    Reader r{text, kActionHeader.size()};
    ActionResult a;
    while (r.ok && !r.done()) {
        const auto tag = r.word();
        if (tag == "exit") {
            a.exitCode = r.number<int>();
        } else if (tag == "stdout") {
            a.stdoutDigest = r.hash();
        } else if (tag == "out") {
            OutputEntry o;
            if (auto h = r.hash()) o.digest = *h;
            o.size = r.number<std::uint64_t>();
            o.executable = r.number<int>() != 0;
            o.path = r.field();
            a.outputs.push_back(std::move(o));
        } else if (tag == "data" && !a.outputs.empty()) {
            auto content = decodeBlob(r.field());
            if (!content) return std::nullopt;
            a.outputs.back().content = std::move(*content);
        } else {
            return std::nullopt;
        }
    }
    if (!r.ok) return std::nullopt;
    return a;
}

std::string encode(const std::vector<DepSet>& manifest) {
    std::string out(kManifestHeader);
    for (const auto& set : manifest) {
        out += std::format("set {}\n", set.size());
        for (const auto& d : set) {
            out += std::format("dep {} ", d.searchIndex);
            putField(out, d.path);
            out += ' ';
            putField(out, d.relName);
            out += '\n';
        }
    }
    return out;
}

std::optional<std::vector<DepSet>> decodeManifest(std::string_view text) {
    if (!text.starts_with(kManifestHeader)) return std::nullopt;
    Reader r{text, kManifestHeader.size()};
    std::vector<DepSet> out;
    while (r.ok && !r.done()) {
        if (r.word() != "set") return std::nullopt;
        const auto n = r.number<std::size_t>();
        if (!r.ok || n > 1'000'000) return std::nullopt;
        DepSet set;
        for (std::size_t i = 0; i < n && r.ok; ++i) {
            if (r.word() != "dep") return std::nullopt;
            DepEntry d;
            d.searchIndex = r.number<int>();
            d.path = r.field();
            d.relName = r.field();
            set.push_back(std::move(d));
        }
        out.push_back(std::move(set));
    }
    if (!r.ok) return std::nullopt;
    return out;
}

// ---------------------------------------------------------------- blobs

namespace {

// Large contents are cut into frames of this size, which cores can share.
constexpr std::size_t kFrame = 8u << 20;

std::string encodeFrames(std::string_view content) {
    std::vector<std::string> frames((content.size() + kFrame - 1) / kFrame);
    std::atomic<bool> ok{true};
    platform::forEachRange(frames.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) {
            const auto part = content.substr(i * kFrame, kFrame);
            frames[i].resize(ZSTD_compressBound(part.size()));
            const std::size_t n = ZSTD_compress(frames[i].data(), frames[i].size(), part.data(), part.size(), 1);
            if (ZSTD_isError(n)) ok = false;
            else frames[i].resize(n);
        }
    }, 1);
    std::string out(1, '\x02');
    if (!ok) return out;
    for (const auto& f : frames) out += f;
    return out;
}

// Every frame but the last holds exactly kFrame bytes.
std::optional<std::vector<std::string_view>> framesOf(std::string_view body) {
    std::vector<std::string_view> out;
    while (!body.empty()) {
        const std::size_t n = ZSTD_findFrameCompressedSize(body.data(), body.size());
        if (ZSTD_isError(n) || n == 0) return std::nullopt;
        out.push_back(body.substr(0, n));
        body.remove_prefix(n);
    }
    return out;
}

// Frames [first, first + count) into `to`, which has room for count * kFrame.
// Returns the bytes written, or nullopt for damaged ones.
std::optional<std::size_t> decodeFrames(const std::vector<std::string_view>& frames, std::size_t first, std::size_t count, char* to) {
    std::vector<std::size_t> sizes(count);
    platform::forEachRange(count, [&](std::size_t from, std::size_t end) {
        for (std::size_t i = from; i < end; ++i)
            sizes[i] = ZSTD_decompress(to + i * kFrame, kFrame, frames[first + i].data(), frames[first + i].size());
    }, 1);
    std::size_t total = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const bool last = first + i + 1 == frames.size();
        if (ZSTD_isError(sizes[i]) || (last ? sizes[i] > kFrame : sizes[i] != kFrame)) return std::nullopt;
        total += sizes[i];
    }
    return total;
}

}  // namespace

std::string encodeBlob(std::string_view content) {
    constexpr std::size_t kMinCompress = 4096;
    if (content.size() > 4 * kFrame)
        if (std::string out = encodeFrames(content); out.size() > 1 && out.size() < content.size()) return out;
    if (content.size() > kMinCompress) {
        std::string out(1 + ZSTD_compressBound(content.size()), '\0');
        out[0] = '\x01';
        const std::size_t n = ZSTD_compress(out.data() + 1, out.size() - 1, content.data(), content.size(), 1);
        if (!ZSTD_isError(n) && n + 1 < content.size()) {
            out.resize(n + 1);
            return out;
        }
    }
    std::string out;
    out.reserve(content.size() + 1);
    out += '\0';
    out += content;
    return out;
}

std::optional<std::string> decodeBlob(std::string_view file) {
    if (file.empty()) return std::nullopt;
    const std::string_view body = file.substr(1);
    if (file[0] == '\0') return std::string(body);
    if (file[0] == '\x02') {
        const auto frames = framesOf(body);
        if (!frames) return std::nullopt;
        std::string out;
        // (A frame of a few bytes can claim kFrame: grown as they prove right.)
        constexpr std::size_t kStep = 64;
        for (std::size_t i = 0; i < frames->size(); i += kStep) {
            const std::size_t n = std::min(kStep, frames->size() - i), before = out.size();
            out.resize(before + n * kFrame);
            const auto got = decodeFrames(*frames, i, n, out.data() + before);
            if (!got) return std::nullopt;
            out.resize(before + *got);
        }
        return out;
    }
    if (file[0] != '\x01') return std::nullopt;
    const unsigned long long size = ZSTD_getFrameContentSize(body.data(), body.size());
    // The frame states its size (ZSTD_compress writes it). A damaged header
    // can claim anything, so it must also fit what the frame's blocks can
    // hold before it is allocated.
    if (size == ZSTD_CONTENTSIZE_UNKNOWN || size == ZSTD_CONTENTSIZE_ERROR) return std::nullopt;
    const unsigned long long bound = ZSTD_decompressBound(body.data(), body.size());
    if (bound == ZSTD_CONTENTSIZE_ERROR || size > bound) return std::nullopt;
    std::string out;
    std::size_t n = 0;
    out.resize_and_overwrite(static_cast<std::size_t>(size), [&](char* to, std::size_t room) {
        n = ZSTD_decompress(to, room, body.data(), body.size());
        return ZSTD_isError(n) ? 0 : n;
    });
    if (ZSTD_isError(n) || n != size) return std::nullopt;
    return out;
}

// ---------------------------------------------------------------- Store

Store::Store(fs::path root) : root_(std::move(root)) {}

fs::path Store::pathOf(std::string_view area, const fp::Hash256& h) const {
    const std::string hex = h.hex();
    return root_ / std::string(area) / hex.substr(0, 2) / hex;
}

fs::path Store::rawPathOf(const fp::Hash256& h) const {
    fs::path p = pathOf("cas", h);
    p += ".raw";
    return p;
}

bool Store::canClone() {
    if (!canClone_) {
        const fs::path probe = root_ / "clone-probe";
        canClone_ = (platform::statFile(probe).exists || platform::atomicWriteUnflushed(probe, "x")) &&
                    platform::cloneFile(probe, root_ / "clone-probe.copy");
    }
    return *canClone_;
}

diag::Result<fp::Hash256> Store::putBlob(std::string_view content, bool raw) {
    const fp::Hash256 digest = fp::hashBytes(content);
    if (raw && canClone()) {
        const fs::path p = rawPathOf(digest);
        if (const auto old = fp::hashFile(p); old && *old == digest) return digest;
        if (auto w = platform::atomicWriteUnflushed(p, content); !w) return std::unexpected(w.error());
        return digest;
    }
    const fs::path p = pathOf("cas", digest);
    // Content-addressed: an intact existing blob is the same content. A damaged
    // one is replaced (reads would reject it forever otherwise).
    if (platform::statFile(p).exists)
        if (auto old = platform::readFile(p))
            if (auto body = decodeBlob(*old); body && fp::hashBytes(*body) == digest) return digest;
    if (auto w = platform::atomicWriteUnflushed(p, encodeBlob(content)); !w) return std::unexpected(w.error());
    return digest;
}

std::optional<std::string> Store::getBlob(const fp::Hash256& digest) {
    const fs::path p = pathOf("cas", digest);
    auto file = platform::readFile(p);
    if (!file) {
        const fs::path raw = rawPathOf(digest);
        file = platform::readFile(raw);
        if (!file) return std::nullopt;
        if (fp::hashBytes(*file) == digest) return std::move(*file);
        std::error_code ec;
        fs::remove(raw, ec);
        return std::nullopt;
    }
    auto text = decodeBlob(*file);
    if (!text || fp::hashBytes(*text) != digest) {
        // Torn or tampered: never serve it (Doc 7 §7.5).
        std::error_code ec;
        fs::remove(p, ec);
        return std::nullopt;
    }
    return std::move(*text);
}

bool Store::writeBlob(const fp::Hash256& digest, const fs::path& to, bool executable) {
    std::error_code ec;
    if (const fs::path raw = rawPathOf(digest); platform::statFile(raw).exists) {
        if (const auto h = fp::hashFile(raw); !h || *h != digest) {
            fs::remove(raw, ec);
            return false;
        }
        if (platform::cloneFile(raw, to, executable)) return true;
        const auto content = getBlob(digest);  // `to` is on another disk
        return content && platform::atomicWriteUnflushed(to, *content, executable);
    }
    const fs::path p = pathOf("cas", digest);
    const auto file = platform::readFile(p);
    if (!file) return false;
    const auto frames = file->starts_with('\x02') ? framesOf(std::string_view(*file).substr(1)) : std::nullopt;
    if (!frames) {
        const auto content = getBlob(digest);
        return content && platform::atomicWriteUnflushed(to, *content, executable);
    }
    // A few frames at a time, on all cores; hashed while they are written.
    constexpr std::size_t kStep = 8;
    std::string piece(kStep * kFrame, '\0');
    fp::Hasher hasher;
    std::future<void> hashing;
    std::size_t at = 0;
    bool damaged = false;
    const bool ok = platform::atomicWriteUnflushed(to, [&]() -> std::optional<std::string_view> {
        if (hashing.valid()) hashing.get();
        const std::size_t n = std::min(kStep, frames->size() - at);
        const auto got = decodeFrames(*frames, at, n, piece.data());
        damaged = !got || (n == 0 && hasher.finish() != digest);
        if (damaged) return std::nullopt;
        at += n;
        const auto view = std::string_view(piece).substr(0, *got);
        if (n) hashing = std::async(std::launch::async, [&hasher, view] { hasher.update(std::as_bytes(std::span(view.data(), view.size()))); });
        return view;
    }, executable).has_value();
    if (hashing.valid()) hashing.get();
    if (damaged) fs::remove(p, ec);
    return ok;
}

diag::Result<OutputEntry> Store::putOutput(std::string path, std::string_view content, bool executable) {
    OutputEntry o{std::move(path), {}, content.size(), executable, std::nullopt};
    // (Large contents go straight to putBlob, so they are not compressed twice.)
    if (content.size() <= kMaxInline * 16 && encodeBlob(content).size() <= kMaxInline) {
        o.digest = fp::hashBytes(content);
        o.content = std::string(content);
        return o;
    }
    // Precompiled headers stay compressed: they are huge, and rarely read back.
    auto d = putBlob(content, !o.path.ends_with(".gch") && !o.path.ends_with(".pch"));
    if (!d) return std::unexpected(d.error());
    o.digest = *d;
    return o;
}

std::optional<std::string> Store::contentOf(const OutputEntry& o) {
    if (!o.content) return getBlob(o.digest);
    if (fp::hashBytes(*o.content) != o.digest) return std::nullopt;
    return o.content;
}

bool Store::hasBlob(const fp::Hash256& digest) const {
    return platform::statFile(pathOf("cas", digest)).exists || platform::statFile(rawPathOf(digest)).exists;
}

diag::Result<void> Store::putAction(const fp::Hash256& key, const ActionResult& r) {
    return platform::atomicWriteUnflushed(pathOf("ac", key), encode(r));
}

std::optional<ActionResult> Store::getAction(const fp::Hash256& key) {
    const fs::path p = pathOf("ac", key);
    auto text = platform::readFile(p);
    if (!text) return std::nullopt;
    auto r = decodeActionResult(*text);
    if (r) {
        std::error_code ec;
        fs::last_write_time(p, fs::file_time_type::clock::now(), ec);  // last use, for eviction
    }
    return r;
}

std::vector<DepSet> Store::getManifest(const fp::Hash256& k1) {
    const fs::path p = pathOf("mf", k1);
    auto text = platform::readFile(p);
    if (!text) return {};
    auto m = decodeManifest(*text);
    if (!m) return {};
    std::error_code ec;
    fs::last_write_time(p, fs::file_time_type::clock::now(), ec);
    return std::move(*m);
}

diag::Result<void> Store::addToManifest(const fp::Hash256& k1, const DepSet& set) {
    auto sets = getManifest(k1);
    std::erase(sets, set);
    sets.insert(sets.begin(), set);
    if (sets.size() > kMaxDepSets) sets.resize(kMaxDepSets);
    return platform::atomicWriteUnflushed(pathOf("mf", k1), encode(sets));
}

Usage Store::usage() const {
    Usage u;
    std::error_code ec;
    for (const char* area : {"cas", "ac", "mf"}) {
        for (fs::recursive_directory_iterator it(root_ / area, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            u.bytes += it->file_size(ec);
            if (std::string_view(area) == "cas") ++u.blobs;
            else if (std::string_view(area) == "ac") ++u.actions;
            else ++u.manifests;
        }
        ec.clear();
    }
    return u;
}

GcResult Store::gc(std::uint64_t quota, std::chrono::seconds grace) {
    GcResult res;
    struct Entry {
        fs::path path;
        fs::file_time_type mtime;
        std::uint64_t size;
    };
    std::vector<Entry> entries;  // AC and manifests
    std::uint64_t total = 0;
    std::error_code ec;
    for (const char* area : {"ac", "mf", "cas"}) {
        for (fs::recursive_directory_iterator it(root_ / area, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const auto size = it->file_size(ec);
            total += size;
            if (std::string_view(area) != "cas") entries.push_back({it->path(), it->last_write_time(ec), size});
        }
        ec.clear();
    }
    res.bytesBefore = total;
    if (total <= quota) {
        res.bytesAfter = total;
        return res;
    }
    // 1. Evict the least recently used entries until under 90% of the quota
    //    (blob bytes are freed by the sweep; count an entry's blobs as it goes).
    std::ranges::sort(entries, [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
    const std::uint64_t target = quota / 10 * 9;
    std::uint64_t projected = total;
    std::set<fs::path> evicted;
    for (const auto& e : entries) {
        if (projected <= target) break;
        projected -= std::min(projected, e.size);
        if (e.path.parent_path().parent_path().filename() == "ac")
            if (auto text = platform::readFile(e.path))
                if (auto r = decodeActionResult(*text))
                    for (const auto& o : r->outputs)
                        if (!o.content) projected -= std::min(projected, o.size);
        fs::remove(e.path, ec);
        evicted.insert(e.path);
        ++res.entriesRemoved;
    }
    // 2. Mark: blobs that surviving AC entries name.
    std::set<std::string> live;
    for (const auto& e : entries) {
        if (evicted.contains(e.path) || e.path.parent_path().parent_path().filename() != "ac") continue;
        if (auto text = platform::readFile(e.path))
            if (auto r = decodeActionResult(*text)) {
                for (const auto& o : r->outputs)
                    if (!o.content) live.insert(o.digest.hex());
                if (r->stdoutDigest) live.insert(r->stdoutDigest->hex());
            }
    }
    // 3. Sweep: unnamed blobs older than the grace period.
    const auto cutoff = fs::file_time_type::clock::now() - grace;
    std::vector<fs::path> blobs;
    for (fs::recursive_directory_iterator it(root_ / "cas", ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) blobs.push_back(it->path());
    for (const auto& b : blobs) {
        if (live.contains(platform::toUtf8(b.stem())) || !olderThan(b, cutoff)) continue;
        if (fs::remove(b, ec)) ++res.blobsRemoved;
    }
    res.bytesAfter = usage().bytes;
    return res;
}

diag::Result<void> Store::clear() {
    std::error_code ec;
    for (const char* area : {"ac", "mf", "cas", "quarantine"}) {
        fs::remove_all(root_ / area, ec);
        if (ec) return diag::fail("E7001", std::format("cannot remove {}: {}", platform::toUtf8(root_ / area), ec.message()));
    }
    return {};
}

namespace {

std::string classId(std::string_view ruleClass) {
    fp::Hasher h;
    h.field("rule-class", ruleClass);
    return h.finish().hexPrefix(16);
}

}  // namespace

diag::Result<void> Store::quarantine(std::string_view ruleClass, std::string_view output, std::string_view cached,
                                     std::string_view fresh) {
    const fs::path dir = root_ / "quarantine" / classId(ruleClass);
    std::error_code ec;
    if (fs::exists(dir / "what", ec)) return {};  // the first report is kept
    fs::create_directories(dir, ec);
    if (ec) return diag::fail("E7001", std::format("cannot create {}: {}", platform::toUtf8(dir), ec.message()));
    const std::string name = platform::toUtf8(platform::fromUtf8(std::string(output)).filename());
    if (auto w = platform::atomicWrite(dir / ("cached-" + name), cached); !w) return w;
    if (auto w = platform::atomicWrite(dir / ("fresh-" + name), fresh); !w) return w;
    // Written last: the class counts as quarantined once this exists.
    return platform::atomicWrite(dir / "what", std::format("{}\n{}\n", ruleClass, output));
}

bool Store::isQuarantined(std::string_view ruleClass) const {
    return platform::statFile(root_ / "quarantine" / classId(ruleClass) / "what").exists;
}

std::vector<Store::Quarantined> Store::quarantined() const {
    std::vector<Quarantined> out;
    std::error_code ec;
    for (fs::directory_iterator it(root_ / "quarantine", ec), end; !ec && it != end; it.increment(ec)) {
        auto text = platform::readFile(it->path() / "what");
        if (!text) continue;
        const auto nl = text->find('\n');
        Quarantined q;
        q.ruleClass = text->substr(0, nl);
        if (nl != std::string::npos) {
            q.output = text->substr(nl + 1);
            while (!q.output.empty() && (q.output.back() == '\n' || q.output.back() == '\r')) q.output.pop_back();
        }
        q.dir = it->path();
        out.push_back(std::move(q));
    }
    std::ranges::sort(out, [](const Quarantined& a, const Quarantined& b) { return a.ruleClass < b.ruleClass; });
    return out;
}

std::optional<fs::path> defaultRoot() {
    if (auto dir = platform::getEnv("WINDHOVER_CACHE_DIR"); dir && !dir->empty()) return platform::fromUtf8(*dir);
    if (auto base = platform::userCacheDir()) return *base / "cache" / "v1";
    return std::nullopt;
}

std::optional<std::uint64_t> parseSize(std::string_view s) {
    std::uint64_t n = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc() || p == s.data()) return std::nullopt;
    std::string_view unit(p, static_cast<std::size_t>(s.data() + s.size() - p));
    if (unit.ends_with("iB") || unit.ends_with("ib")) unit.remove_suffix(2);
    else if (unit.ends_with("B") || unit.ends_with("b")) unit.remove_suffix(1);
    std::uint64_t mult = 1;
    if (unit.empty()) mult = 1;
    else if (unit == "K" || unit == "k") mult = 1ull << 10;
    else if (unit == "M" || unit == "m") mult = 1ull << 20;
    else if (unit == "G" || unit == "g") mult = 1ull << 30;
    else if (unit == "T" || unit == "t") mult = 1ull << 40;
    else return std::nullopt;
    return n * mult;
}

std::uint64_t quotaBytes() {
    if (auto v = platform::getEnv("WINDHOVER_CACHE_MAX_SIZE"))
        if (auto n = parseSize(*v)) return *n;
    return 10ull << 30;
}

// ---------------------------------------------------------------- dependencies

std::vector<std::string> parseDepfile(std::string_view text) {
    // "target: dep dep", continued over lines by a backslash at the line end.
    // Backslash escapes a space or '#'; "$$" is '$'; a backslash before a
    // newline continues the line. Only the first rule counts.
    std::vector<std::string> out;
    std::string cur;
    bool afterColon = false;
    auto flush = [&] {
        if (!cur.empty() && afterColon) out.push_back(cur);
        cur.clear();
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            const char n = text[i + 1];
            if (n == '\n' || (n == '\r' && i + 2 < text.size() && text[i + 2] == '\n')) {
                flush();
                i += n == '\r' ? 2 : 1;
                continue;
            }
            if (n == ' ' || n == '#' || n == '\\') {
                cur += n;
                ++i;
                continue;
            }
            cur += c;
            continue;
        }
        if (c == '$' && i + 1 < text.size() && text[i + 1] == '$') {
            cur += '$';
            ++i;
            continue;
        }
        if (c == ':' && !afterColon && (i + 1 >= text.size() || text[i + 1] == ' ' || text[i + 1] == '\n' ||
                                        text[i + 1] == '\r' || text[i + 1] == '\t')) {
            cur.clear();
            afterColon = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            flush();
            continue;
        }
        if (c == '\n') {
            flush();
            if (afterColon) break;  // end of the first rule
            continue;
        }
        cur += c;
    }
    flush();
    return out;
}

std::vector<std::string> parseShowIncludes(std::string_view output, std::string_view prefix, std::string* rest) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < output.size()) {
        auto nl = output.find('\n', pos);
        const std::size_t end = nl == std::string_view::npos ? output.size() : nl + 1;
        std::string_view line = output.substr(pos, end - pos);
        pos = end;
        if (!prefix.empty() && line.starts_with(prefix)) {
            std::string_view p = line.substr(prefix.size());
            while (!p.empty() && (p.front() == ' ' || p.front() == '\t')) p.remove_prefix(1);
            while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) p.remove_suffix(1);
            if (!p.empty()) out.emplace_back(p);
        } else if (rest) {
            *rest += line;
        }
    }
    return out;
}

std::vector<std::string> includeSearchDirs(const std::vector<std::string>& argv) {
    // GCC and Clang search -iquote (quoted includes only), then -I, then
    // -isystem, then -idirafter; MSVC searches /I then /external:I in order.
    static constexpr std::array<std::string_view, 9> kFlags{"-iquote", "-I", "-isystem", "-idirafter", "/I",
                                                           "/external:I", "-external:I", "-imsvc", "/imsvc"};
    std::vector<std::vector<std::string>> byFlag(kFlags.size());
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        for (std::size_t f = 0; f < kFlags.size(); ++f) {
            if (!a.starts_with(kFlags[f])) continue;
            std::string dir = a.substr(kFlags[f].size());
            if (dir.empty() && i + 1 < argv.size()) dir = argv[++i];
            if (!dir.empty()) byFlag[f].push_back(std::move(dir));
            break;
        }
    }
    std::vector<std::string> out;
    for (const auto& v : byFlag) out.insert(out.end(), v.begin(), v.end());
    return out;
}

std::vector<DepEntry> describeDep(const std::string& path, const std::vector<std::string>& searchDirs) {
    std::vector<DepEntry> out;
    const std::string normal = fp::normalizePath(path);
#ifdef _WIN32
    const std::string p = fp::asciiLower(normal);
#else
    const std::string& p = normal;
#endif
    for (std::size_t i = 0; i < searchDirs.size(); ++i) {
#ifdef _WIN32
        std::string dir = fp::asciiLower(fp::normalizePath(searchDirs[i]));
#else
        std::string dir = fp::normalizePath(searchDirs[i]);
#endif
        if (dir.empty()) continue;
        if (!dir.ends_with('/')) dir += '/';
        if (p.starts_with(dir) && p.size() > dir.size())
            out.push_back({path, static_cast<int>(i), normal.substr(dir.size())});
    }
    if (out.empty()) out.push_back({path, -1, ""});
    return out;
}

}  // namespace windhover::cache
