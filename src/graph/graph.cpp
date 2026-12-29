#include <windhover/graph/graph.hpp>

#include <windhover/fp/path.hpp>

#include <algorithm>
#include <format>

namespace windhover::graph {

std::string_view toString(ArtifactKind k) noexcept {
    switch (k) {
        case ArtifactKind::Source: return "source";
        case ArtifactKind::Object: return "object";
        case ArtifactKind::DepInfo: return "depinfo";
        case ArtifactKind::StaticLib: return "static-lib";
        case ArtifactKind::ImportLib: return "import-lib";
        case ArtifactKind::SharedLib: return "shared-lib";
        case ArtifactKind::Executable: return "executable";
        case ArtifactKind::Pdb: return "pdb";
        case ArtifactKind::Aux: return "aux";
        case ArtifactKind::Stamp: return "stamp";
        case ArtifactKind::Generated: return "generated";
    }
    return "?";
}

std::vector<std::size_t> unityChunks(const std::vector<std::string>& sortedPaths, unsigned batch) {
    std::vector<std::size_t> out;
    if (batch < 2) batch = 2;
    std::size_t cur = 0;
    for (const auto& p : sortedPaths) {
        ++cur;
        // First 8 bytes of the path's hash, so boundaries are the same on every machine.
        std::uint64_t h = 0;
        const auto d = fp::hashBytes(p);
        for (int i = 0; i < 8; ++i) h = (h << 8) | d.bytes[static_cast<std::size_t>(i)];
        if (h % batch == 0 || cur >= 2 * static_cast<std::size_t>(batch)) {
            out.push_back(cur);
            cur = 0;
        }
    }
    if (cur) out.push_back(cur);
    return out;
}

std::string_view toString(ActionKind k) noexcept {
    switch (k) {
        case ActionKind::Compile: return "compile";
        case ActionKind::Archive: return "archive";
        case ActionKind::Link: return "link";
        case ActionKind::Copy: return "copy";
        case ActionKind::Stamp: return "stamp";
        case ActionKind::Generate: return "generate";
        case ActionKind::Deploy: return "deploy";
        case ActionKind::Pch: return "pch";
    }
    return "?";
}

std::span<const ActionId> Graph::consumersOf(ArtifactId a) const {
    const auto b = consumerOffsets_.at(a.v), e = consumerOffsets_.at(a.v + 1);
    return std::span<const ActionId>(consumers_.data() + b, e - b);
}

namespace {

template <class F>
void forEachInput(const Action& a, F&& f) {
    for (auto x : a.inputs) f(x);
    for (auto x : a.implicitInputs) f(x);
    for (auto x : a.orderOnly) f(x);
}

}  // namespace

void Graph::index() {
    // Consumers in CSR form.
    std::vector<std::uint32_t> counts(artifacts_.size() + 1, 0);
    for (const auto& a : actions_) forEachInput(a, [&](ArtifactId x) { ++counts[x.v + 1]; });
    for (std::size_t i = 1; i < counts.size(); ++i) counts[i] += counts[i - 1];
    consumerOffsets_ = counts;
    consumers_.assign(counts.back(), ActionId{});
    std::vector<std::uint32_t> fill(counts.begin(), counts.end() - 1);
    for (std::uint32_t i = 0; i < actions_.size(); ++i)
        forEachInput(actions_[i], [&](ArtifactId x) { consumers_[fill[x.v]++] = ActionId{i}; });

    // Topological order of actions (Kahn), ties broken by id for determinism.
    std::vector<std::uint32_t> indeg(actions_.size(), 0);
    for (std::uint32_t i = 0; i < actions_.size(); ++i)
        forEachInput(actions_[i], [&](ArtifactId x) {
            if (artifacts_[x.v].producer.valid()) ++indeg[i];
        });
    std::vector<std::uint32_t> ready;
    for (std::uint32_t i = 0; i < actions_.size(); ++i)
        if (indeg[i] == 0) ready.push_back(i);
    std::ranges::reverse(ready);
    topo_.clear();
    while (!ready.empty()) {
        const auto i = ready.back();
        ready.pop_back();
        topo_.push_back(ActionId{i});
        std::vector<std::uint32_t> next;
        auto release = [&](ArtifactId out) {
            for (auto c : consumersOf(out))
                if (--indeg[c.v] == 0) next.push_back(c.v);
        };
        for (auto o : actions_[i].outputs) release(o);
        for (auto o : actions_[i].implicitOutputs) release(o);
        std::ranges::sort(next, std::greater<>());
        ready.insert(ready.end(), next.begin(), next.end());
    }

    fp::Hasher h;
    h.field("graph", "v1");
    h.field("config", meta_.config);
    h.field("toolchain", meta_.toolchainFingerprint);
    for (const auto& a : actions_) h.field("action", a.identity);
    contentHash_ = h.finish();
}

fp::Hash256 actionIdentity(const Action& a, const std::vector<Artifact>& artifacts, const GraphMeta& meta) {
    // Portable mode: the project root becomes $SRC, so checkouts at other
    // paths compute the same identity.
    const std::string_view root = meta.cachePortable ? std::string_view(meta.root) : std::string_view();
    auto m = [&](const std::string& s) { return root.empty() ? s : fp::mapRoot(s, root, "$SRC"); };
    fp::Hasher h;
    h.field("kind", static_cast<std::uint64_t>(a.kind));
    h.field("tool", meta.toolchainFingerprint);
    for (const auto& x : a.argv) h.field("arg", m(x));
    h.field("rsp", m(a.rspContent));
    for (const auto& [k, v] : meta.env) {
        h.field("envk", k);
        h.field("envv", m(v));
    }
    for (auto x : a.inputs) h.field("in", m(artifacts[x.v].path));
    for (auto x : a.implicitInputs) h.field("implicit", m(artifacts[x.v].path));
    for (auto x : a.orderOnly) h.field("orderonly", m(artifacts[x.v].path));
    for (auto x : a.outputs) h.field("out", m(artifacts[x.v].path));
    for (auto x : a.implicitOutputs) h.field("implicitout", m(artifacts[x.v].path));
    h.field("cwd", m(meta.root));
    return h.finish();
}

GraphBuilder::GraphBuilder(GraphMeta meta, bool caseInsensitivePaths)
    : meta_(std::move(meta)), caseInsensitive_(caseInsensitivePaths) {}

ArtifactId GraphBuilder::artifact(std::string_view path, ArtifactKind kind) {
    std::string norm = fp::normalizePath(path);
    std::string key = caseInsensitive_ ? fp::asciiLower(norm) : norm;
    auto [it, inserted] = index_.try_emplace(key, static_cast<std::uint32_t>(artifacts_.size()));
    if (inserted) artifacts_.push_back(Artifact{std::move(norm), kind, ActionId{}});
    return ArtifactId{it->second};
}

bool exportsModule(const Action& a) { return a.kind == ActionKind::Compile && a.outputs.size() == 2; }

bool isThinArchive(const Action& a) {
    return a.kind == ActionKind::Archive &&
           std::ranges::any_of(a.argv, [](std::string_view x) { return x == "qcsDT" || x == "--thin"; });
}

namespace {

// Doc 7 §7.1: what Windhover's own cache may store. Never trade correctness for
// hit rate: shared-PDB compiles (/Zi, /ZI), MSVC module interfaces and
// incremental links (history-dependent .ilk) are not cached.
ActionCache cachePolicy(const Action& a, const std::vector<Artifact>& artifacts) {
    auto hasArg = [&](std::string_view x) { return std::ranges::find(a.argv, x) != a.argv.end(); };
    switch (a.kind) {
        case ActionKind::Compile:
            if (hasArg("/ifcOutput")) return ActionCache::None;
            if (hasArg("/Zi") || hasArg("/ZI") || hasArg("-Zi") || hasArg("-ZI")) return ActionCache::None;
            return ActionCache::Direct;
        // Thin archives (Doc 19 P12) are made faster than looked up.
        case ActionKind::Archive: return isThinArchive(a) ? ActionCache::None : ActionCache::Declared;
        // GCC/Clang precompiled headers and std module BMIs embed absolute
        // paths (Doc 6 §6.6): the cache keeps them per folder and off the remote.
        // An MSVC PCH and its object are one entry: they only work as a pair.
        case ActionKind::Pch:
            return hasArg("/interface") ? ActionCache::None : ActionCache::Direct;
        // A generator the user declared deterministic (Doc 10 §10.6): keyed by its
        // tool, arguments and declared inputs.
        case ActionKind::Generate: return a.cacheable ? ActionCache::Declared : ActionCache::None;
        case ActionKind::Link:
            for (auto o : a.implicitOutputs)
                if (artifacts[o.v].path.ends_with(".ilk")) return ActionCache::None;
            for (const auto& x : a.argv)
                if (fp::asciiLower(x) == "/incremental" || fp::asciiLower(x) == "/debug:fastlink")
                    return ActionCache::None;
            if (fp::asciiLower(a.rspContent).find("/debug:fastlink") != std::string::npos) return ActionCache::None;
            return ActionCache::Declared;
        default: return ActionCache::None;
    }
}

}  // namespace

ActionId GraphBuilder::addAction(Action a) {
    const ActionId id{static_cast<std::uint32_t>(actions_.size())};
    if (meta_.ownCache) a.cache = cachePolicy(a, artifacts_);
    auto claim = [&](ArtifactId out) {
        auto& art = artifacts_[out.v];
        if (art.producer.valid()) {
            const auto& other = actions_[art.producer.v];
            diag::Error e = diag::makeError(
                "E2002", std::format("two actions produce the same file '{}'", art.path));
            e.notes.push_back(std::format("first: {}", other.description));
            e.notes.push_back(std::format("second: {}", a.description));
            e.help.push_back("give one of the targets a different `output_name`");
            errors_.push_back(std::move(e));
        } else {
            art.producer = id;
        }
    };
    for (auto o : a.outputs) claim(o);
    for (auto o : a.implicitOutputs) claim(o);
    actions_.push_back(std::move(a));
    return id;
}

Result<Graph> GraphBuilder::freeze() && {
    if (!errors_.empty()) return std::unexpected(errors_.front());

    // Tarjan SCC over actions (artifact edges collapsed to producer -> consumer).
    const std::uint32_t n = static_cast<std::uint32_t>(actions_.size());
    std::vector<std::vector<std::uint32_t>> succ(n);
    for (std::uint32_t i = 0; i < n; ++i)
        forEachInput(actions_[i], [&](ArtifactId x) {
            const auto p = artifacts_[x.v].producer;
            if (p.valid()) succ[p.v].push_back(i);
        });
    std::vector<std::int64_t> idx(n, -1), low(n, 0);
    std::vector<bool> onStack(n, false);
    std::vector<std::uint32_t> stack;
    std::int64_t counter = 0;
    std::vector<std::vector<std::uint32_t>> cycles;
    // Iterative Tarjan to avoid deep recursion on long chains.
    for (std::uint32_t s = 0; s < n; ++s) {
        if (idx[s] != -1) continue;
        std::vector<std::pair<std::uint32_t, std::size_t>> work{{s, 0}};
        idx[s] = low[s] = counter++;
        stack.push_back(s);
        onStack[s] = true;
        while (!work.empty()) {
            auto& [v, ei] = work.back();
            if (ei < succ[v].size()) {
                const std::uint32_t w = succ[v][ei++];
                if (idx[w] == -1) {
                    idx[w] = low[w] = counter++;
                    stack.push_back(w);
                    onStack[w] = true;
                    work.emplace_back(w, 0);
                } else if (onStack[w]) {
                    low[v] = std::min(low[v], idx[w]);
                }
            } else {
                const std::uint32_t vv = v;
                if (low[vv] == idx[vv]) {
                    std::vector<std::uint32_t> comp;
                    std::uint32_t w;
                    do {
                        w = stack.back();
                        stack.pop_back();
                        onStack[w] = false;
                        comp.push_back(w);
                    } while (w != vv);
                    const bool selfLoop = std::ranges::find(succ[vv], vv) != succ[vv].end();
                    if (comp.size() > 1 || selfLoop) cycles.push_back(std::move(comp));
                }
                work.pop_back();
                if (!work.empty()) {
                    auto& parent = work.back().first;
                    low[parent] = std::min(low[parent], low[vv]);
                }
            }
        }
    }
    if (!cycles.empty()) {
        diag::Error e = diag::makeError("E2001", std::format("dependency cycle between {} actions", cycles.front().size()));
        for (const auto& c : cycles) {
            std::string chain;
            for (auto a : c) chain += actions_[a].description + " -> ";
            chain += actions_[c.front()].description;
            e.notes.push_back("cycle: " + chain);
        }
        return std::unexpected(std::move(e));
    }

    for (auto& a : actions_) a.identity = actionIdentity(a, artifacts_, meta_);
    Graph g;
    g.meta_ = std::move(meta_);
    g.artifacts_ = std::move(artifacts_);
    g.actions_ = std::move(actions_);
    g.targets_ = std::move(targets_);
    g.index();
    return g;
}

}  // namespace windhover::graph
