// The build graph: a frozen bipartite DAG of artifacts (files) and actions
// (commands) for one configuration (Doc 4 §4.A.1, Doc 5 §5.1).
#pragma once

#include <windhover/diag/error.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/model/model.hpp>
#include <windhover/toolchain/toolchain.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

namespace windhover::graph {

using diag::Result;

struct ArtifactId {
    std::uint32_t v = UINT32_MAX;
    [[nodiscard]] bool valid() const noexcept { return v != UINT32_MAX; }
    friend bool operator==(ArtifactId, ArtifactId) = default;
    friend auto operator<=>(ArtifactId, ArtifactId) = default;
};

struct ActionId {
    std::uint32_t v = UINT32_MAX;
    [[nodiscard]] bool valid() const noexcept { return v != UINT32_MAX; }
    friend bool operator==(ActionId, ActionId) = default;
    friend auto operator<=>(ActionId, ActionId) = default;
};

enum class ArtifactKind : std::uint8_t {
    Source, Object, DepInfo, StaticLib, ImportLib, SharedLib, Executable, Pdb, Aux, Stamp, Generated
};

enum class ActionKind : std::uint8_t { Compile, Archive, Link, Copy, Stamp, Generate, Deploy, Pch };

// How Windhover's own cache ([cache] backend = "windhover", Doc 7) treats an action.
//   Direct:   two-level key (sources + discovered headers): compiles
//   Declared: one key over every declared input: archives, links
enum class ActionCache : std::uint8_t { None, Direct, Declared };

[[nodiscard]] std::string_view toString(ArtifactKind) noexcept;
[[nodiscard]] std::string_view toString(ActionKind) noexcept;

struct Artifact {
    std::string path;  // absolute, normalized, '/'-separated
    ArtifactKind kind = ArtifactKind::Source;
    ActionId producer;  // invalid for sources
};

struct Action {
    ActionKind kind = ActionKind::Stamp;
    std::uint32_t target = UINT32_MAX;  // model::TargetId::v; UINT32_MAX for global actions
    std::string description;            // "CXX mathlib/src/vec.cpp"
    std::vector<std::string> argv;      // argv[0] = absolute tool path; empty for Stamp
    std::string rspPath;                // absolute; empty if no response file
    std::string rspContent;             // UTF-8 (encoded per the toolchain when written)
    toolchain::DepsStyle depsStyle = toolchain::DepsStyle::GccDepfile;
    bool hasDeps = false;               // header dependencies are reported (compile actions)
    std::string depfile;                // GccDepfile style only
    std::vector<ArtifactId> inputs;
    std::vector<ArtifactId> implicitInputs;
    std::vector<ArtifactId> orderOnly;
    std::vector<ArtifactId> outputs;
    // Generate only: where the tool writes each output (parallel to outputs);
    // the `__generate` wrapper moves changed files into place.
    std::vector<std::string> stagedOutputs;
    // Deploy only (runtime DLLs, Doc 9 §9.6.1): inputs[0] is the linked image,
    // outputs[0] the stamp, argv the folders searched for DLLs.
    std::vector<ArtifactId> implicitOutputs;
    std::string pool;                   // "" or "link"
    bool restat = false;                // outputs may keep their mtime (early cutoff)
    bool unity = false;                 // compile of a unity chunk; implicitInputs start with its members
    bool projectPch = false;            // Pch, Compile: makes or uses one of ProjectModel::projectPchs
    bool removeOutputFirst = false;     // delete outputs before running (ar)
    std::vector<ArtifactId> preserveIfEquivalent;  // import libs: keep mtime if content-equivalent
    ActionCache cache = ActionCache::None;         // set by GraphBuilder when GraphMeta::ownCache
    bool cacheable = false;             // Generate only: the step declared cacheable = true (not serialized)
    fp::Hash256 identity;               // Doc 5 §5.1
};
// Whether a compile also writes a module's BMI, its second output.
[[nodiscard]] bool exportsModule(const Action& a);
// `ar` making an archive that only names its members (Doc 19 P12).
[[nodiscard]] bool isThinArchive(const Action& a);

// Unity chunking (Doc 6 §6.6): splits sources sorted by path into chunks of
// about `batch` files. A chunk ends after a path whose hash is 0 mod batch
// (content-defined, so adding a file disturbs about one chunk) or when it
// reaches 2 * batch files. Returns chunk sizes in order.
[[nodiscard]] std::vector<std::size_t> unityChunks(const std::vector<std::string>& sortedPaths, unsigned batch);

struct TargetInfo {
    std::string name;
    model::TargetKind kind = model::TargetKind::Executable;
    ArtifactId primaryOutput;            // exe, dll or static lib
    std::vector<ArtifactId> outputs;     // everything the target's "phony" covers
    std::optional<model::TestSpec> test; // set for test targets
};

// Information the executor and exporters need besides the actions.
struct GraphMeta {
    std::string projectName;
    std::string config;
    std::string root;      // absolute project root
    std::string buildDir;  // absolute out/<config>
    toolchain::Family family = toolchain::Family::Gcc;
    toolchain::RspEncoding rspEncoding = toolchain::RspEncoding::Utf8;
    std::string showIncludesPrefix;
    fp::Hash256 toolchainFingerprint;
    std::vector<std::pair<std::string, std::string>> env;  // compile/link environment (empty: inherit)
    std::string compilerLauncher;  // prefixed to compile commands in build.ninja (sccache); not part of identities
    // Added to ninja's environment for the launcher ([cache] remote); not part of identities.
    std::vector<std::pair<std::string, std::string>> launcherEnv;
    bool ownCache = false;  // [cache] backend = "windhover": cacheable actions run through `__cache`
    bool componentAuto = false;  // link_mode = "auto" built the static libraries as shared ones
    std::string editPlugin;           // function_edits: the compiler plugin, or empty; not part of identities
    std::string cacheRemote;          // its remote (http(s) URL), or empty; not part of identities
    bool cacheRemoteWritable = false; // this machine uploads results
    bool cachePortable = false;       // identities use $SRC for the root (Doc 7 §7.6)
    // Files windhover writes before running Ninja (write-if-changed): PCH
    // wrapper headers and stubs, unity sources (Doc 6 §6.6). Absolute path, content.
    std::vector<std::pair<std::string, std::string>> files;
    // ProjectModel::moduleScans: what the module edges of this graph rest on.
    std::vector<std::pair<std::string, std::string>> moduleScans;
};

class Graph {
public:
    [[nodiscard]] std::span<const Action> actions() const noexcept { return actions_; }
    [[nodiscard]] std::span<const Artifact> artifacts() const noexcept { return artifacts_; }
    [[nodiscard]] std::span<const TargetInfo> targets() const noexcept { return targets_; }
    [[nodiscard]] const Action& action(ActionId id) const { return actions_.at(id.v); }
    [[nodiscard]] const Artifact& artifact(ArtifactId id) const { return artifacts_.at(id.v); }
    [[nodiscard]] const GraphMeta& meta() const noexcept { return meta_; }
    [[nodiscard]] ActionId producerOf(ArtifactId a) const { return artifacts_.at(a.v).producer; }
    [[nodiscard]] std::span<const ActionId> consumersOf(ArtifactId a) const;
    [[nodiscard]] std::span<const ActionId> topoOrder() const noexcept { return topo_; }
    [[nodiscard]] const fp::Hash256& contentHash() const noexcept { return contentHash_; }

    // Binary serialization (graph.bin, Doc 3 §3.5). The caller provides the
    // header key that decides whether the cached graph can be reused.
    [[nodiscard]] std::string serialize(const fp::Hash256& inputsKey) const;
    // Returns the graph if `bytes` is a well-formed graph.bin; the inputs key
    // that was stored with it is written to `inputsKey`.
    [[nodiscard]] static Result<Graph> deserialize(std::string_view bytes, fp::Hash256& inputsKey);

private:
    friend class GraphBuilder;
    void index();  // builds consumers (CSR), topological order and the content hash

    GraphMeta meta_;
    std::vector<Artifact> artifacts_;
    std::vector<Action> actions_;
    std::vector<TargetInfo> targets_;
    std::vector<std::uint32_t> consumerOffsets_;
    std::vector<ActionId> consumers_;
    std::vector<ActionId> topo_;
    fp::Hash256 contentHash_;
};

class GraphBuilder {
public:
    explicit GraphBuilder(GraphMeta meta, bool caseInsensitivePaths);

    // Returns the existing artifact for an equal (normalized) path.
    ArtifactId artifact(std::string_view path, ArtifactKind kind);
    [[nodiscard]] const std::string& artifactPath(ArtifactId id) const { return artifacts_.at(id.v).path; }
    // Adds an action; its outputs must not already have a producer (E2002 at freeze).
    ActionId addAction(Action a);
    void addTarget(TargetInfo t) { targets_.push_back(std::move(t)); }
    // A file written before Ninja runs (GraphMeta::files).
    void addFile(std::string path, std::string content) { meta_.files.emplace_back(std::move(path), std::move(content)); }

    // Makes compiles leave out the functions that another object of the same
    // links defines (shared_functions.hpp).
    void shareFunctions(const model::SharedFunctions& shared);

    // Validates (unique outputs, no cycles), computes identities, indexes.
    [[nodiscard]] Result<Graph> freeze() &&;

private:
    GraphMeta meta_;
    bool caseInsensitive_;
    std::vector<Artifact> artifacts_;
    std::vector<Action> actions_;
    std::vector<TargetInfo> targets_;
    std::vector<std::string> keys_;
    std::unordered_map<std::string, std::uint32_t> index_;
    std::vector<diag::Error> errors_;
};

// Computes the identity hash of an action (Doc 5 §5.1): kind, tool
// fingerprint, argv, response-file content, environment, declared input and
// output paths.
[[nodiscard]] fp::Hash256 actionIdentity(const Action& a, const std::vector<Artifact>& artifacts,
                                         const GraphMeta& meta);

// Plans the whole graph for a project model: compile, archive and link
// actions with object paths out/<cfg>/obj/<target>/<hash8>_<stem>.obj.
[[nodiscard]] Result<Graph> plan(const model::ProjectModel& pm, const toolchain::Toolchain& tc);

}  // namespace windhover::graph
