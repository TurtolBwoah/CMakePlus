// graph.bin: the serialized graph plus the key of the inputs it was planned
// from, so a no-op build can skip resolve and plan (Doc 3 §3.4).
//
// Layout: "CMPGRAPH" u32(version) key[32] body... checksum[32]
// The checksum is BLAKE3 over everything before it; any truncation or bit
// flip makes deserialize() fail, and the caller just re-plans.
#include <windhover/graph/graph.hpp>

#include <charconv>
#include <cstring>
#include <future>

namespace windhover::graph {

namespace {

constexpr std::string_view kMagic = "CMPGRAPH";
constexpr std::uint32_t kVersion = 13;  // 2: TargetInfo.test, 3: Generate actions, 4: Deploy, 5: launcher, 6: PCH, files, 7: launcherEnv, 8: own cache, 9: portable, 10: project PCHs, 11: test cases and inputs, 12: module scans, 13: function edits

class Writer {
public:
    void u8(std::uint8_t v) { out_.push_back(static_cast<char>(v)); }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out_.push_back(static_cast<char>(v >> (8 * i)));
    }
    void str(std::string_view s) {
        u32(static_cast<std::uint32_t>(s.size()));
        out_.append(s);
    }
    void hash(const fp::Hash256& h) { out_.append(reinterpret_cast<const char*>(h.bytes.data()), h.bytes.size()); }
    void ids(const std::vector<ArtifactId>& v) {
        u32(static_cast<std::uint32_t>(v.size()));
        for (auto x : v) u32(x.v);
    }
    void strs(const std::vector<std::string>& v) {
        u32(static_cast<std::uint32_t>(v.size()));
        for (const auto& s : v) str(s);
    }
    std::string& data() { return out_; }

private:
    std::string out_;
};

class Reader {
public:
    explicit Reader(std::string_view d) : d_(d) {}
    bool ok() const { return ok_; }
    std::uint8_t u8() {
        if (!need(1)) return 0;
        return static_cast<std::uint8_t>(d_[pos_++]);
    }
    std::uint32_t u32() {
        if (!need(4)) return 0;
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(static_cast<unsigned char>(d_[pos_ + i])) << (8 * i);
        pos_ += 4;
        return v;
    }
    std::string str() {
        const auto n = u32();
        if (!need(n)) return {};
        std::string s(d_.substr(pos_, n));
        pos_ += n;
        return s;
    }
    fp::Hash256 hash() {
        fp::Hash256 h;
        if (!need(32)) return h;
        std::memcpy(h.bytes.data(), d_.data() + pos_, 32);
        pos_ += 32;
        return h;
    }
    std::vector<ArtifactId> ids(std::uint32_t limit) {
        const auto n = u32();
        std::vector<ArtifactId> v;
        if (!need(static_cast<std::size_t>(n) * 4)) return v;
        v.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto x = u32();
            if (x >= limit) ok_ = false;
            v.push_back(ArtifactId{x});
        }
        return v;
    }
    std::vector<std::string> strs() {
        const auto n = u32();
        std::vector<std::string> v;
        if (n <= (d_.size() - pos_) / 4) v.reserve(n);  // each has a length
        for (std::uint32_t i = 0; i < n && ok_; ++i) v.push_back(str());
        return v;
    }
    bool atEnd() const { return pos_ == d_.size(); }

private:
    bool need(std::size_t n) {
        if (!ok_ || d_.size() - pos_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }
    std::string_view d_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

}  // namespace

std::string Graph::serialize(const fp::Hash256& inputsKey) const {
    Writer w;
    w.data().append(kMagic);
    w.u32(kVersion);
    w.hash(inputsKey);
    // meta
    w.str(meta_.projectName);
    w.str(meta_.config);
    w.str(meta_.root);
    w.str(meta_.buildDir);
    w.u8(static_cast<std::uint8_t>(meta_.family));
    w.u8(static_cast<std::uint8_t>(meta_.rspEncoding));
    w.str(meta_.showIncludesPrefix);
    w.hash(meta_.toolchainFingerprint);
    w.str(meta_.compilerLauncher);
    w.u8(static_cast<std::uint8_t>((meta_.ownCache ? 1 : 0) | (meta_.cacheRemoteWritable ? 2 : 0) |
                                 (meta_.cachePortable ? 4 : 0) | (meta_.componentAuto ? 8 : 0)));
    w.str(meta_.editPlugin);
    w.str(meta_.cacheRemote);
    w.u32(static_cast<std::uint32_t>(meta_.launcherEnv.size()));
    for (const auto& [k, v] : meta_.launcherEnv) {
        w.str(k);
        w.str(v);
    }
    w.u32(static_cast<std::uint32_t>(meta_.files.size()));
    for (const auto& [k, v] : meta_.files) {
        w.str(k);
        w.str(v);
    }
    w.u32(static_cast<std::uint32_t>(meta_.moduleScans.size()));
    for (const auto& [k, v] : meta_.moduleScans) {
        w.str(k);
        w.str(v);
    }
    w.u32(static_cast<std::uint32_t>(meta_.env.size()));
    for (const auto& [k, v] : meta_.env) {
        w.str(k);
        w.str(v);
    }
    // artifacts
    w.u32(static_cast<std::uint32_t>(artifacts_.size()));
    for (const auto& a : artifacts_) {
        w.str(a.path);
        w.u8(static_cast<std::uint8_t>(a.kind));
        w.u32(a.producer.v);
    }
    // actions
    w.u32(static_cast<std::uint32_t>(actions_.size()));
    for (const auto& a : actions_) {
        w.u8(static_cast<std::uint8_t>(a.kind));
        w.u32(a.target);
        w.str(a.description);
        w.strs(a.argv);
        w.str(a.rspPath);
        w.str(a.rspContent);
        w.u8(static_cast<std::uint8_t>(a.depsStyle));
        w.u8(a.hasDeps ? 1 : 0);
        w.str(a.depfile);
        w.ids(a.inputs);
        w.ids(a.implicitInputs);
        w.ids(a.orderOnly);
        w.ids(a.outputs);
        w.strs(a.stagedOutputs);
        w.ids(a.implicitOutputs);
        w.str(a.pool);
        w.u8(static_cast<std::uint8_t>((a.restat ? 1 : 0) | (a.removeOutputFirst ? 2 : 0) | (a.unity ? 4 : 0) | (a.projectPch ? 32 : 0) |
                                       (static_cast<unsigned>(a.cache) << 3)));
        w.ids(a.preserveIfEquivalent);
        w.hash(a.identity);
    }
    // targets
    w.u32(static_cast<std::uint32_t>(targets_.size()));
    for (const auto& t : targets_) {
        w.str(t.name);
        w.u8(static_cast<std::uint8_t>(t.kind));
        w.u32(t.primaryOutput.v);
        w.ids(t.outputs);
        w.u8(t.test ? 1 : 0);
        if (t.test) {
            w.strs(t.test->args);
            w.str(std::to_string(t.test->timeoutSeconds));
            w.str(t.test->workingDir);
            w.strs(t.test->labels);
            w.u8(t.test->parallelCases ? 1 : 0);
            w.u8(t.test->inputs ? 1 : 0);
            if (t.test->inputs) w.strs(*t.test->inputs);
        }
    }
    w.hash(fp::hashBytes(w.data()));
    return std::move(w.data());
}

Result<Graph> Graph::deserialize(std::string_view bytes, fp::Hash256& inputsKey) {
    auto bad = [] { return diag::fail("", "graph.bin is corrupt or from another version"); };
    if (bytes.size() < kMagic.size() + 4 + 32 + 32 || !bytes.starts_with(kMagic)) return bad();
    const std::string_view body = bytes.substr(0, bytes.size() - 32);
    fp::Hash256 stored;
    std::memcpy(stored.bytes.data(), bytes.data() + body.size(), 32);
    // Checked next to the parsing, which stays within `body` whatever it holds.
    auto intact = std::async(std::launch::async, [&] { return fp::hashBytes(body) == stored; });

    Reader r(body.substr(kMagic.size()));
    if (r.u32() != kVersion) return bad();
    inputsKey = r.hash();
    Graph g;
    auto& m = g.meta_;
    m.projectName = r.str();
    m.config = r.str();
    m.root = r.str();
    m.buildDir = r.str();
    m.family = static_cast<toolchain::Family>(r.u8());
    m.rspEncoding = static_cast<toolchain::RspEncoding>(r.u8());
    m.showIncludesPrefix = r.str();
    m.toolchainFingerprint = r.hash();
    m.compilerLauncher = r.str();
    const auto cacheFlags = r.u8();
    m.ownCache = (cacheFlags & 1) != 0;
    m.cacheRemoteWritable = (cacheFlags & 2) != 0;
    m.cachePortable = (cacheFlags & 4) != 0;
    m.componentAuto = (cacheFlags & 8) != 0;
    m.editPlugin = r.str();
    m.cacheRemote = r.str();
    const auto nlenv = r.u32();
    for (std::uint32_t i = 0; i < nlenv && r.ok(); ++i) {
        auto k = r.str();
        auto v = r.str();
        m.launcherEnv.emplace_back(std::move(k), std::move(v));
    }
    const auto nfiles = r.u32();
    for (std::uint32_t i = 0; i < nfiles && r.ok(); ++i) {
        auto k = r.str();
        auto v = r.str();
        m.files.emplace_back(std::move(k), std::move(v));
    }
    const auto nscans = r.u32();
    for (std::uint32_t i = 0; i < nscans && r.ok(); ++i) {
        auto k = r.str();
        auto v = r.str();
        m.moduleScans.emplace_back(std::move(k), std::move(v));
    }
    const auto nenv = r.u32();
    for (std::uint32_t i = 0; i < nenv && r.ok(); ++i) {
        auto k = r.str();
        auto v = r.str();
        m.env.emplace_back(std::move(k), std::move(v));
    }
    const auto nart = r.u32();
    if (!r.ok() || nart > bytes.size()) return bad();
    g.artifacts_.reserve(nart);
    for (std::uint32_t i = 0; i < nart && r.ok(); ++i) {
        Artifact a;
        a.path = r.str();
        a.kind = static_cast<ArtifactKind>(r.u8());
        a.producer = ActionId{r.u32()};
        g.artifacts_.push_back(std::move(a));
    }
    const auto nact = r.u32();
    if (!r.ok() || nact > bytes.size() / 32) return bad();  // each has its identity
    g.actions_.reserve(nact);
    for (std::uint32_t i = 0; i < nact && r.ok(); ++i) {
        Action a;
        a.kind = static_cast<ActionKind>(r.u8());
        a.target = r.u32();
        a.description = r.str();
        a.argv = r.strs();
        a.rspPath = r.str();
        a.rspContent = r.str();
        a.depsStyle = static_cast<toolchain::DepsStyle>(r.u8());
        a.hasDeps = r.u8() != 0;
        a.depfile = r.str();
        a.inputs = r.ids(nart);
        a.implicitInputs = r.ids(nart);
        a.orderOnly = r.ids(nart);
        a.outputs = r.ids(nart);
        a.stagedOutputs = r.strs();
        a.implicitOutputs = r.ids(nart);
        a.pool = r.str();
        const auto flags = r.u8();
        a.restat = (flags & 1) != 0;
        a.removeOutputFirst = (flags & 2) != 0;
        a.unity = (flags & 4) != 0;
        a.projectPch = (flags & 32) != 0;
        if (((flags >> 3) & 3) > 2) return bad();
        a.cache = static_cast<ActionCache>((flags >> 3) & 3);
        a.preserveIfEquivalent = r.ids(nart);
        a.identity = r.hash();
        g.actions_.push_back(std::move(a));
    }
    for (const auto& a : g.artifacts_)
        if (a.producer.valid() && a.producer.v >= nact) return bad();
    const auto ntgt = r.u32();
    for (std::uint32_t i = 0; i < ntgt && r.ok(); ++i) {
        TargetInfo t;
        t.name = r.str();
        t.kind = static_cast<model::TargetKind>(r.u8());
        t.primaryOutput = ArtifactId{r.u32()};
        t.outputs = r.ids(nart);
        if (r.u8() != 0) {
            model::TestSpec ts;
            ts.args = r.strs();
            const std::string timeout = r.str();
            auto [ptr, ec] = std::from_chars(timeout.data(), timeout.data() + timeout.size(), ts.timeoutSeconds);
            if (ec != std::errc{} || ptr != timeout.data() + timeout.size()) return bad();
            ts.workingDir = r.str();
            ts.labels = r.strs();
            ts.parallelCases = r.u8() != 0;
            if (r.u8() != 0) ts.inputs = r.strs();
            t.test = std::move(ts);
        }
        if (t.primaryOutput.v >= nart) return bad();
        g.targets_.push_back(std::move(t));
    }
    if (!r.ok() || !r.atEnd()) return bad();
    g.index();
    if (!intact.get()) return bad();
    return g;
}

}  // namespace windhover::graph
