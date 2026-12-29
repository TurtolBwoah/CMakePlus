// Plans the action graph for a project model (Doc 16 §16.7).
#include <windhover/graph/graph.hpp>

#include <windhover/fp/path.hpp>
#include <windhover/model/project_pch.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace windhover::graph {

namespace {

bool isRegularFile(const std::string& p) {
    const auto st = platform::statFile(platform::fromUtf8(p));
    return st.exists && !st.isDirectory;
}

#ifdef _WIN32
constexpr bool kCaseInsensitive = true;
#else
constexpr bool kCaseInsensitive = false;
#endif

// A line of a std_pch wrapper. The sources may include the header only under a
// condition, so it need not exist for this compiler.
std::string guardedInclude(const std::string& header) {
    return std::format("#if __has_include(<{0}>)\n#include <{0}>\n#endif\n", header);
}
// With macros that turn off warnings of the library, for sources that define
// them. Not defined afterwards: the sources still do that, in their own words.
std::string quietIncludes(const std::vector<std::string>& macros, const auto& headers) {
    std::string text;
    for (const auto& m : macros) text += std::format("#ifndef {0}\n#define {0}\n#define WINDHOVER{0}\n#endif\n", m);
    for (const auto& h : headers) text += guardedInclude(h);
    for (const auto& m : macros) text += std::format("#ifdef WINDHOVER{0}\n#undef {0}\n#undef WINDHOVER{0}\n#endif\n", m);
    return text;
}

// Microsoft's library: std::format ends in this function template, and every
// source compiles it again with all it uses (560 functions, a third of the code
// of Windhover itself). With a precompiled header, sources only declare it (`prefix`
// is "extern ") and one file next to it defines it. Not std::vformat_to: callers
// inline its few lines, and std::format_to took 5% longer without that. Nor with
// Clang when it optimizes: it inlines std::vformat too, and formatting an int took
// 50 ns instead of 30 without that (MSVC: no difference).
std::string formatTemplates(std::string_view prefix) {
    // _MSC_VER: the versions known to have it as a template.
    return std::format("#if defined(__cpp_lib_format) && _MSC_VER >= 1932 && _MSC_VER < 1960 && "
                       "!(defined(__clang__) && defined(__OPTIMIZE__))\n"
                       "{}template std::string std::vformat(std::string_view, std::format_args);\n#endif\n", prefix);
}
bool usesFormat(const toolchain::CompileOptions& o, const auto& headers) {
    return o.cxxStd >= toolchain::CxxStd::Cxx20 &&
           std::ranges::any_of(headers, [](const std::string& h) { return h == "format" || h == "print"; });
}

std::string stemOf(std::string_view path) {
    auto slash = path.find_last_of('/');
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    auto dot = name.find_last_of('.');
    return std::string(dot == std::string_view::npos ? name : name.substr(0, dot));
}

}  // namespace

Result<Graph> plan(const model::ProjectModel& pm, const toolchain::Toolchain& tc) {
    GraphMeta meta;
    meta.projectName = pm.projectName;
    meta.config = pm.config.name;
    meta.root = fp::normalizePath(platform::toUtf8(pm.root));
    meta.buildDir = fp::joinPath(meta.root, "out/" + pm.config.name);
    meta.family = tc.family();
    meta.rspEncoding = tc.rspEncoding();
    meta.showIncludesPrefix = tc.showIncludesPrefix();
    meta.toolchainFingerprint = tc.fingerprint().hash;
    meta.env = tc.environment();
    meta.compilerLauncher = pm.compilerLauncher;
    meta.launcherEnv = pm.launcherEnv;
    meta.ownCache = pm.ownCache;
    if (pm.config.functionEdits && !pm.ownCache && pm.compilerLauncher.empty()) meta.editPlugin = tc.editPlugin();
    meta.componentAuto = pm.config.componentAuto;
    meta.cacheRemote = pm.cacheRemote;
    meta.cacheRemoteWritable = pm.cacheRemoteWritable;
    meta.cachePortable = pm.cachePortable;
    meta.moduleScans = pm.moduleScans;

    const std::string bd = meta.buildDir;
    const auto& nm = tc.naming();
    GraphBuilder b(meta, kCaseInsensitive);

    const bool manyPrograms = std::ranges::count(pm.targets, model::TargetKind::Executable, &model::Target::kind) >= 8;

    // The standard library module (Doc 18 L7), one per distinct set of
    // compile flags: key -> {BMI, object}.
    std::map<std::string, std::pair<ArtifactId, ArtifactId>> stdModules;

    // Paths in it are relative to the root, where compilers run.
    const auto addModuleMap = [&](toolchain::ModuleOptions m) {
        m.bmi = fp::relativeTo(m.bmi, meta.root, kCaseInsensitive);
        for (auto& [name, bmi] : m.imports) bmi = fp::relativeTo(bmi, meta.root, kCaseInsensitive);
        if (auto map = tc.moduleMap(m)) b.addFile(m.mapFile, std::move(*map));
    };

    // The project's own modules by name, per target.
    struct PlannedModule {
        const model::ModuleUnit* unit = nullptr;
        ArtifactId bmi, stdBmi;  // stdBmi: of the std module it may import
    };
    std::vector<std::map<std::string, PlannedModule>> ownModules(pm.targets.size());

    // Per target: the artifact other targets link against.
    std::vector<ArtifactId> linkArtifact(pm.targets.size());
    // Static libraries' objects: thin archives (Doc 19 P12) only name them, so
    // links depend on the members themselves (for cache keys and Ninja).
    std::vector<std::vector<ArtifactId>> archiveMembers(pm.targets.size());
    std::vector<ArtifactId> primary(pm.targets.size());
    // An object library's objects, for the targets that list it in their deps.
    std::vector<std::vector<ArtifactId>> libraryObjects(pm.targets.size());
    ArtifactId lastFunction;  // the object of msvcLastFunctionObject(), once a link needs it

    auto rspPathFor = [&](std::string_view content, std::string_view salt) {
        // Named by content; portable mode leaves the root out, so the
        // command line (and the cache identity) match across checkouts.
        const std::string_view root = meta.cachePortable ? std::string_view(meta.root) : std::string_view();
        fp::Hasher h;
        h.field("rsp", fp::mapRoot(content, root, "$SRC"));
        h.field("salt", fp::mapRoot(salt, root, "$SRC"));
        return std::format("{}/rsp/{}.rsp", bd, h.finish().hexPrefix(16));
    };

    // Shared std_pch (Doc 18 L6): std_pch targets whose standard-library PCH
    // would be compiled with the same command share one PCH of the union of
    // their headers, in out/<cfg>/pch/std-<key>/.
    struct SharedStdPch {
        std::set<std::string> headers;
        std::vector<std::string> users;  // target names, plan order
        std::string dir;
        bool planned = false;
    };
    std::map<std::string, SharedStdPch> sharedStd;
    std::vector<std::string> stdPchKey(pm.targets.size());  // by target id; empty: not shared
    for (const auto& t : pm.targets) {
        if (!t.pch || !t.pch->header.empty() || t.pch->owner.v != t.id.v) continue;
        if (model::shadowsStdHeader(t.compile, t.pch->stdHeaders)) continue;
        toolchain::CompileOptions o = model::stdPchOptions(t.compile);
        o.pch = toolchain::PchOptions{toolchain::PchOptions::Mode::Create, "HDR", "PCH"};
        std::string keyText;
        for (const auto& x : tc.compile(o, toolchain::CompileRequest{"HDR", "PCH", "PCH.d"}).argv)
            keyText += fp::mapRoot(x, meta.root, "$SRC") + "\n";  // the same folder name in every checkout
        for (const auto& m : t.pch->quietMacros) keyText += "quiet " + m + "\n";
        const std::string key = fp::hashBytes(keyText).hexPrefix(12);
        auto& s = sharedStd[key];
        s.headers.insert(t.pch->stdHeaders.begin(), t.pch->stdHeaders.end());
        s.users.push_back(t.name);
        s.dir = std::format("{}/pch/std-{}", bd, key);
        stdPchKey[t.id.v] = key;
    }

    // Sources that several targets compile with the same command (a test main,
    // shared helpers) are compiled once: command with a placeholder object -> object.
    std::map<std::string, int> sourceUses;
    for (const auto& t : pm.targets)
        for (const auto& src : t.sources) ++sourceUses[src.path];
    std::map<std::string, ArtifactId> sharedObjects;

    // Without a `batch`, small projects get small unity chunks: a few long
    // compiles would leave cores idle. The machine's cores do not count, so
    // object files are the same everywhere; powers of two keep most chunk
    // boundaries when a project grows past a step.
    const unsigned unityBatch = pm.config.unityBatch ? *pm.config.unityBatch
                                                     : sourceUses.size() < 64 ? 4 : sourceUses.size() < 128 ? 8 : 16;

    // ---- precompiled headers (Doc 8 §8.6, Doc 6 §6.6)
    struct PlannedPch {
        std::string dir;
        toolchain::PchOptions use;
        ArtifactId file, object;  // object: MSVC only
        ArtifactId templates;     // object with the formatTemplates, if any
    };
    const auto pchIn = [&](std::string dir, std::string_view name, bool format, const PlannedPch* base = nullptr) {
        PlannedPch p;
        const std::string wrapper = dir + "/windhover_pch.hxx";
        const std::string file = nm.pchHasObject ? std::format("{}/{}.pch", dir, name) : wrapper + nm.pchSuffix;
        p.file = b.artifact(file, ArtifactKind::Aux);
        if (base) {  // its users link the objects of the one it adds to
            p.object = base->object;
            p.templates = base->templates;
        } else if (nm.pchHasObject) {
            p.object = b.artifact(dir + "/windhover_pch" + nm.objectSuffix, ArtifactKind::Object);
            if (format) p.templates = b.artifact(dir + "/windhover_format" + nm.objectSuffix, ArtifactKind::Object);
        }
        p.use = toolchain::PchOptions{toolchain::PchOptions::Mode::Use, wrapper, file};
        if (base) p.use.base = nm.pchHasObject ? base->use.file : base->use.header;
        p.dir = std::move(dir);
        return p;
    };
    // With portable cache keys GCC's precompiled headers name the project's files
    // relative to the wrapper: other checkouts can then use them too. (Not when
    // `out` is a link to another place.)
    std::error_code linkEc;
    const bool relativePchs = !nm.pchHasObject && !nm.pchExtends && meta.cachePortable &&
                              std::filesystem::weakly_canonical(bd, linkEc) == std::filesystem::weakly_canonical(meta.root, linkEc) /
                                                                                   fp::relativeTo(bd, meta.root, kCaseInsensitive);
    const auto includeIn = [&](const PlannedPch& p, const std::string& header) {
        if (relativePchs && header.starts_with(meta.root + "/"))
            return std::format("#include \"{}{}\"\n", toolchain::upFrom(p.dir, meta.root), header.substr(meta.root.size()));
        return std::format("#include \"{}\"\n", header);
    };
    const auto buildPch = [&](const PlannedPch& p, std::uint32_t target, std::string text, const std::string& users,
                              std::string description, toolchain::CompileOptions opts, bool codegen,
                              const std::vector<ArtifactId>& headers, const std::vector<ArtifactId>& orderOnly, bool project, bool keep = false) {
        const bool object = nm.pchHasObject && p.use.base.empty();
        if (object && p.templates.valid()) text += formatTemplates("extern ");
        Action a;
        a.kind = ActionKind::Pch;
        a.target = target;
        a.description = std::move(description);
        a.projectPch = project;
        a.orderOnly = orderOnly;
        b.addFile(p.use.header, text);
        std::string source = p.use.header;
        if (object) {
            source = p.dir + "/windhover_pch.cxx";
            b.addFile(source, std::format("// Generated by windhover: builds the precompiled header of {} (/Yc with /FI).\n", users));
        }
        opts.language = toolchain::Language::Cxx;
        opts.pch = toolchain::PchOptions{toolchain::PchOptions::Mode::Create, p.use.header, p.use.file, codegen, p.use.base};
        const std::string out = object ? b.artifactPath(p.object) : p.use.file;
        toolchain::CompileRequest req{source, out, out + ".d"};
        auto inv = tc.compile(opts, req);
        a.argv = std::move(inv.argv);
        a.depsStyle = inv.depsStyle;
        for (const auto& x : inv.implicitOutputs) a.implicitOutputs.push_back(b.artifact(x, ArtifactKind::Aux));
        a.hasDeps = true;
        if (inv.depsStyle == toolchain::DepsStyle::GccDepfile) a.depfile = req.depfile;
        a.inputs.push_back(b.artifact(source, ArtifactKind::Source));
        a.implicitInputs = headers;
        if (object) {
            a.implicitInputs.push_back(b.artifact(p.use.header, ArtifactKind::Source));
            a.outputs.push_back(p.object);
            a.implicitOutputs.push_back(p.file);
            // As for compiles below. The step then also waits when the object
            // was written this second: link.exe tells archive members apart by
            // whole seconds, and fails (LNK1236) when this one changed in place.
            a.preserveIfEquivalent.push_back(p.object);
            a.restat = true;
        } else {
            a.outputs.push_back(p.file);
        }
        // Without [cache] too: every source waits for the standard headers, which
        // hardly ever change. A build from scratch in the same folder takes them from there.
        if (keep && !opts.timeTrace) a.cache = ActionCache::Direct;
        b.addAction(std::move(a));
        if (!object || !p.templates.valid()) return;
        // A step of its own: the sources need not wait for it.
        const std::string defs = p.dir + "/windhover_format.cxx";
        b.addFile(defs, "// Generated by windhover: the code behind std::format, for all users of this precompiled header.\n" + formatTemplates(""));
        opts.pch = p.use;
        const std::string obj = b.artifactPath(p.templates);
        inv = tc.compile(opts, toolchain::CompileRequest{defs, obj, obj + ".d"});
        Action d;
        d.kind = ActionKind::Pch;
        d.target = target;
        d.description = std::format("CXX std::format for {}", users);
        d.argv = std::move(inv.argv);
        d.depsStyle = inv.depsStyle;
        for (const auto& x : inv.implicitOutputs) d.implicitOutputs.push_back(b.artifact(x, ArtifactKind::Aux));
        d.hasDeps = true;
        d.projectPch = project;
        d.orderOnly = orderOnly;
        d.inputs.push_back(b.artifact(defs, ArtifactKind::Source));
        d.implicitInputs = {b.artifact(p.use.header, ArtifactKind::Source), p.file};
        d.outputs.push_back(p.templates);
        d.preserveIfEquivalent.push_back(p.templates);
        d.restat = true;
        b.addAction(std::move(d));
    };
    std::set<std::string> defineHeaders;  // PchOptions::defines
    std::vector<std::optional<PlannedPch>> projectPchs(pm.projectPchs.size());

    for (const auto& t : pm.targets) {
        TargetInfo info;
        info.name = t.name;
        info.kind = t.kind;
        info.test = t.test;

        // ---- generate (Doc 10 §10.6, Doc 5 §5.4)
        for (const auto& ga : t.generates) {
            Action a;
            a.kind = ActionKind::Generate;
            a.target = t.id.v;
            a.description = std::format("GEN {}/{}", t.name, ga.name);
            if (ga.toolTarget) {
                const ArtifactId exe = primary[ga.toolTarget->v];
                a.argv.push_back(b.artifactPath(exe));
                a.implicitInputs.push_back(exe);
                // The program is not relinked when only the code of a DLL
                // changes, but its output may differ.
                std::set<std::uint32_t> dlls;
                auto collect = [&](auto&& self, std::uint32_t of) -> void {
                    for (auto dep : pm.targets[of].linkDeps)
                        if (pm.targets[dep.v].kind == model::TargetKind::SharedLibrary && dlls.insert(dep.v).second)
                            self(self, dep.v);
                };
                collect(collect, ga.toolTarget->v);
                for (auto dll : dlls) a.implicitInputs.push_back(primary[dll]);
            } else {
                a.argv.push_back(ga.tool);
                if (!ga.tool.starts_with("__")) a.implicitInputs.push_back(b.artifact(ga.tool, ArtifactKind::Source));
            }
            a.argv.insert(a.argv.end(), ga.args.begin(), ga.args.end());
            for (const auto& in : ga.inputs) a.inputs.push_back(b.artifact(in, ArtifactKind::Source));
            for (const auto& out : ga.outputs) {
                a.outputs.push_back(b.artifact(out, ArtifactKind::Generated));
                const std::string rel = fp::relativeTo(out, t.genDir, kCaseInsensitive);
                a.stagedOutputs.push_back(fp::joinPath(t.genDir + "/.new", rel));
            }
            a.restat = ga.restat;
            a.cacheable = ga.cacheable;
            // Restored from the cache, unchanged outputs keep their mtime too.
            if (ga.cacheable && ga.restat) a.preserveIfEquivalent = a.outputs;
            // runtime_dir: copies next to the program, part of building the target.
            std::vector<Action> copies;
            if (!ga.runtimeDir.empty())
                for (std::size_t i = 0; i < ga.outputs.size(); ++i) {
                    Action c;
                    c.kind = ActionKind::Copy;
                    c.target = t.id.v;
                    const std::string to = std::format("{}/bin/{}/{}", bd, ga.runtimeDir, fp::relativeTo(ga.outputs[i], t.genDir, kCaseInsensitive));
                    c.description = std::format("COPY {}", fp::relativeTo(to, meta.root, kCaseInsensitive));
                    c.argv = {"__copy", ga.outputs[i], to};
                    c.inputs.push_back(a.outputs[i]);
                    c.outputs.push_back(b.artifact(to, ArtifactKind::Aux));
                    c.restat = true;
                    info.outputs.push_back(c.outputs.front());
                    copies.push_back(std::move(c));
                }
            b.addAction(std::move(a));
            for (auto& c : copies) b.addAction(std::move(c));
        }
        std::vector<ArtifactId> genHeaders;
        for (const auto& h : t.genHeaderDeps) genHeaders.push_back(b.artifact(h, ArtifactKind::Generated));

        // ---- precompiled header (Doc 8 §8.6, Doc 6 §6.6)
        const bool anyCxx = std::ranges::any_of(t.sources, [](const model::SourceFile& f) {
            return f.language == toolchain::Language::Cxx;
        });
        const bool needsPch = std::ranges::any_of(t.sources, [](const model::SourceFile& f) {
            return f.language == toolchain::Language::Cxx && !f.pchExcluded && !f.projectPch;
        });
        std::optional<PlannedPch> pchUse;
        std::set<ArtifactId> pchObjects;  // MSVC: of all precompiled headers its sources use
        const auto targetPch = [&] {
            const auto& owner = pm.targets[t.pch->owner.v];
            SharedStdPch* shared = stdPchKey[owner.id.v].empty() ? nullptr : &sharedStd.at(stdPchKey[owner.id.v]);
            const std::string dir = shared ? shared->dir : std::format("{}/obj/{}/pch", bd, owner.name);
            const bool format = shared ? usesFormat(owner.compile, shared->headers) : usesFormat(owner.compile, owner.pch->stdHeaders);
            auto planned = pchIn(dir, shared ? "std" : owner.name, format);
            if (shared ? !shared->planned : owner.id == t.id) {
                std::string text, users = t.name, description;
                std::vector<ArtifactId> orderOnly, headers;
                if (shared) {
                    shared->planned = true;
                    users.clear();
                    for (const auto& u : shared->users) users += (users.empty() ? "" : ", ") + u;
                    text = std::format("// Generated by windhover: the std_pch of targets {}.\n", users);
                    text += quietIncludes(t.pch->quietMacros, shared->headers);
                    description = shared->users.size() == 1
                                      ? std::format("PCH std ({})", shared->users.front())
                                      : std::format("PCH std ({} +{})", shared->users.front(), shared->users.size() - 1);
                } else {
                    text = std::format("// Generated by windhover: the precompiled header of target {}.\n", t.name);
                    if (t.pch->header.empty()) {
                        text += "// std_pch: the standard headers its sources include.\n";
                        text += quietIncludes(t.pch->quietMacros, t.pch->stdHeaders);
                    } else {
                        text += includeIn(planned, t.pch->header);
                        headers.push_back(b.artifact(t.pch->header, ArtifactKind::Source));
                    }
                    description = t.pch->header.empty()
                                      ? std::format("PCH std ({})", t.name)
                                      : std::format("PCH {}", fp::relativeTo(t.pch->header, meta.root, kCaseInsensitive));
                    orderOnly = genHeaders;
                }
                if (t.pch->header.empty()) text += nm.pchEnd;
                buildPch(planned, t.id.v, text, std::format("{} {}", shared ? "targets" : "target", users), std::move(description),
                         shared ? model::stdPchOptions(t.compile) : t.compile, t.pch->header.empty(), headers, orderOnly, false, shared != nullptr);
            }
            return planned;
        };
        if (t.pch && needsPch) pchUse = targetPch();
        // project_pch: planned by the first target that uses it.
        const auto projectPchOf = [&](auto&& self, std::size_t k) -> const PlannedPch& {
            auto& planned = projectPchs[k];
            if (!planned) {
                const auto& pp = pm.projectPchs[k];
                std::optional<PlannedPch> base;  // costs a fraction of a new one
                if (tc.pchExtends(pp.compile)) base = pp.base ? self(self, *pp.base) : targetPch();
                planned = pchIn(std::format("{}/pch/project-{}", bd, pp.name), "project", usesFormat(pp.compile, pp.stdHeaders), base ? &*base : nullptr);
                std::string text = "// Generated by windhover (project_pch): headers that all its sources include.\n";
                std::vector<ArtifactId> inputs;
                if (base) inputs.push_back(base->file);
                else text += quietIncludes(pp.quietMacros, pp.stdHeaders);
                for (const auto& h : pp.roots) text += h.starts_with('<') ? std::format("#include {}\n", h) : includeIn(*planned, h);
                text += nm.pchEnd;
                std::string description = std::format("PCH {}", fp::relativeTo(pp.roots.front(), meta.root, kCaseInsensitive));
                if (pp.roots.size() > 1) description += std::format(" (+{})", pp.roots.size() - 1);
                toolchain::CompileOptions opts = pp.compile;
                opts.timeTrace = t.compile.timeTrace;
                buildPch(*planned, t.id.v, text, "this project", std::move(description), std::move(opts), false, inputs, genHeaders, true);
            }
            return *planned;
        };

        // ---- the std module (import_std): built once per flag set and shared
        ArtifactId stdBmi, stdObject;
        if (t.importStd && anyCxx) {
            toolchain::CompileOptions so = t.compile;
            so.language = toolchain::Language::Cxx;
            so.pch.reset();
            so.includes.clear();  // the std module sees only the standard library
            so.warnings = toolchain::Warnings::Off;
            so.warningsAsErrors = false;
            auto source = tc.stdModuleSource(so);
            if (!source) {
                diag::Error e = diag::makeError("E3005", std::format("target '{}' sets import_std, but {}", t.name, source.error()));
                e.notes.push_back(std::format("toolchain: {}", tc.describe()));
                return std::unexpected(std::move(e));
            }
            // The key is the command line with placeholder paths: same flags, same module.
            // Position-independent code serves programs and libraries alike.
            if (!nm.hasImportLibs) so.positionIndependent = true;
            so.modules = toolchain::ModuleOptions{toolchain::ModuleOptions::Unit::Interface, "std", "BMI", {}, "MAP"};
            std::string keyText = *source;
            for (const auto& x : tc.compile(so, toolchain::CompileRequest{*source, "OBJ", "OBJ.d"}).argv) keyText += "\n" + x;
            const std::string key = fp::hashBytes(keyText).hexPrefix(12);
            const std::string dir = std::format("{}/std/{}", bd, key);
            const std::string bmi = dir + "/std" + tc.bmiSuffix();
            auto it = stdModules.find(key);
            if (it == stdModules.end()) {
                const std::string object = dir + "/std" + nm.objectSuffix;
                so.modules->bmi = bmi;
                so.modules->mapFile = bmi + ".map";
                addModuleMap(*so.modules);
                toolchain::CompileRequest req{*source, object, object + ".d"};
                auto inv = tc.compile(so, req);
                Action a;
                a.kind = ActionKind::Pch;  // a precompiled interface: path-bound
                a.target = t.id.v;
                a.description = std::format("STD module ({})", key.substr(0, 8));
                a.argv = std::move(inv.argv);
                a.depsStyle = inv.depsStyle;
                for (const auto& x : inv.implicitOutputs) a.implicitOutputs.push_back(b.artifact(x, ArtifactKind::Aux));
                a.hasDeps = true;
                if (inv.depsStyle == toolchain::DepsStyle::GccDepfile) a.depfile = req.depfile;
                a.inputs.push_back(b.artifact(*source, ArtifactKind::Source));
                const ArtifactId objId = b.artifact(object, ArtifactKind::Object);
                const ArtifactId bmiId = b.artifact(bmi, ArtifactKind::Aux);
                a.outputs.push_back(objId);
                a.implicitOutputs.push_back(bmiId);
                b.addAction(std::move(a));
                it = stdModules.emplace(key, std::pair{bmiId, objId}).first;
            }
            stdBmi = it->second.first;
            stdObject = it->second.second;
        }

        // ---- C++20 modules (Doc 5 §5.3): the edges come from the sources, read while planning
        const auto objectPath = [&](const std::string& rel) {
            return std::format("{}/obj/{}/{}_{}{}", bd, t.name, fp::hashBytes(rel).hexPrefix(8), stemOf(rel), nm.objectSuffix);
        };
        const auto bmiPath = [&](const std::string& rel) {
            const std::string obj = objectPath(rel);
            return obj.substr(0, obj.size() - nm.objectSuffix.size()) + tc.bmiSuffix();
        };
        if (!tc.supportsModules())
            if (const auto it = std::ranges::find_if(t.sources, [](const auto& s) { return s.module && s.module->importable(); }); it != t.sources.end()) {
                diag::Error e = diag::makeError("E0428", std::format("[target.{}]: '{}' is a C++20 module, which {} cannot compile", t.name, it->relPath, tc.describe()));
                e.loc = t.loc;
                e.help.push_back("install another Clang (brew install llvm) and point the CXX environment variable at its clang++");
                return std::unexpected(std::move(e));
            }
        auto& modules = ownModules[t.id.v];
        {
            std::map<std::string, std::string> declaredIn;
            for (const auto& src : t.sources) {
                if (!src.module || !src.module->importable()) continue;
                const auto [it, fresh] = declaredIn.emplace(src.module->name, src.relPath);
                if (!fresh) {
                    diag::Error e = diag::makeError("E0427", std::format("[target.{}]: '{}' and '{}' both declare the module '{}'",
                                                                         t.name, it->second, src.relPath, src.module->name));
                    e.loc = t.loc;
                    e.help.push_back("give one of them another name, or list it in `exclude`");
                    return std::unexpected(std::move(e));
                }
                modules.emplace(src.module->name, PlannedModule{&*src.module, b.artifact(bmiPath(src.relPath), ArtifactKind::Aux), stdBmi});
            }
        }
        // This target's modules first, then those of everything it depends on.
        const auto findModule = [&](const std::string& name) -> const PlannedModule* {
            std::set<std::uint32_t> seen{t.id.v};
            std::vector<std::uint32_t> todo{t.id.v};
            for (std::size_t i = 0; i < todo.size(); ++i) {
                const auto& own = ownModules[todo[i]];
                if (const auto it = own.find(name); it != own.end()) return &it->second;
                for (const auto d : pm.targets[todo[i]].directDeps)
                    if (seen.insert(d.v).second) todo.push_back(d.v);
            }
            return nullptr;
        };
        // What a compile may import: compilers also want the BMIs of indirect imports.
        // A name that no source declares is left for the compiler to report.
        const auto importsOf = [&](const model::ModuleUnit& unit) {
            std::map<std::string, ArtifactId> found;
            if (stdBmi.valid()) found.emplace("std", stdBmi);
            std::vector<const model::ModuleUnit*> todo{&unit};
            for (std::size_t i = 0; i < todo.size(); ++i)
                for (const auto& name : todo[i]->imports) {
                    const auto* m = found.contains(name) ? nullptr : findModule(name);
                    if (!m) continue;
                    found.emplace(name, m->bmi);
                    if (m->stdBmi.valid()) found.emplace("std", m->stdBmi);
                    todo.push_back(m->unit);
                }
            return found;
        };

        // ---- compile units: one per source, or unity chunks (Doc 8 §8.7)
        struct Unit {
            std::string path;  // what the compiler compiles
            std::string rel;   // for the object name
            toolchain::Language language;
            std::vector<std::string> members;  // unity: the sources it includes
            bool pch = true;
            std::optional<std::size_t> projectPch{};
            std::string content{};             // unity: the text of `path`
            const model::ModuleUnit* module = nullptr;
        };
        std::vector<Unit> units;
        {
            std::vector<const model::SourceFile*> pool;
            for (const auto& src : t.sources) {
                // A source without the target's PCH would take it away from its whole chunk.
                if (pm.config.unity && src.language == toolchain::Language::Cxx && !src.unityExcluded &&
                    !(pchUse && src.pchExcluded))
                    pool.push_back(&src);
                else
                    units.push_back(Unit{src.path, src.relPath, src.language, {}, !src.pchExcluded, src.projectPch, {}, src.module ? &*src.module : nullptr});
            }
            std::vector<std::string> rels;
            for (const auto* p : pool) rels.push_back(p->relPath);
            std::size_t at = 0;
            for (const std::size_t n : unityChunks(rels, unityBatch)) {
                // Isolated sources leave after the split, so the other chunks stay as they are.
                std::vector<const model::SourceFile*> chunk;
                for (const auto* src : std::span(pool).subspan(at, n)) {
                    if (pm.unityIsolated.contains(src->path)) units.push_back(Unit{src->path, src->relPath, src->language, {}, !src->pchExcluded});
                    else chunk.push_back(src);
                }
                at += n;
                if (chunk.size() == 1) {
                    units.push_back(Unit{chunk[0]->path, chunk[0]->relPath, chunk[0]->language, {}, !chunk[0]->pchExcluded});
                } else if (!chunk.empty()) {
                    const std::string path = std::format("{}/obj/{}/unity/unity_{}.cxx", bd, t.name, fp::hashBytes(chunk[0]->relPath).hexPrefix(8));
                    Unit u{path, fp::relativeTo(path, meta.root, kCaseInsensitive), toolchain::Language::Cxx, {}};
                    u.content = std::format("// Generated by windhover: a unity chunk of target {} ({} files).\n", t.name, chunk.size());
                    for (const auto* src : chunk) {
                        u.content += std::format("#include \"{}\"\n", src->path);
                        u.members.push_back(src->path);
                    }
                    units.push_back(std::move(u));
                }
            }
            std::ranges::stable_sort(units, [](const Unit& x, const Unit& y) { return x.rel < y.rel; });
        }

        // ---- compile
        std::vector<ArtifactId> objects;
        std::vector<std::string> objPaths;
        for (const auto& src : units) {
            const std::string rel = src.rel;
            const std::string obj = objectPath(rel);
            toolchain::CompileOptions opts = t.compile;
            opts.language = src.language;
            const PlannedPch* pch = nullptr;
            std::map<std::string, ArtifactId> imports;
            if (src.language == toolchain::Language::Cxx) {
                if (src.projectPch) pch = &projectPchOf(projectPchOf, *src.projectPch);
                else if (src.pch && pchUse) pch = &*pchUse;
                if (pch) opts.pch = pch->use;
                if (src.projectPch && nm.pchDefinesAfter) {
                    const auto& made = pm.projectPchs[*src.projectPch].compile.defines;
                    std::string after;
                    std::erase_if(opts.defines, [&](const std::string& d) {
                        if (std::ranges::find(made, d) != made.end()) return false;
                        const auto eq = d.find('=');
                        after += std::format("#define {} {}\n", d.substr(0, eq), eq == std::string::npos ? "1" : d.substr(eq + 1));
                        return true;
                    });
                    if (!after.empty()) {
                        opts.pch->defines = std::format("{}/defines-{}.hxx", pch->dir, fp::hashBytes(after).hexPrefix(8));
                        if (defineHeaders.insert(opts.pch->defines).second)
                            b.addFile(opts.pch->defines, "// Generated by windhover: defines of a target that the headers before it do not depend on.\n" + after);
                    }
                }
                if (pch && pch->object.valid()) pchObjects.insert(pch->object);
                if (pch && pch->templates.valid()) pchObjects.insert(pch->templates);
                if (src.module) {
                    imports = importsOf(*src.module);
                    auto& m = opts.modules.emplace();
                    if (src.module->importable()) {
                        m.unit = src.module->kind == model::ModuleUnit::Kind::Interface ? toolchain::ModuleOptions::Unit::Interface
                                                                                        : toolchain::ModuleOptions::Unit::InternalPartition;
                        m.name = src.module->name;
                        m.bmi = bmiPath(rel);
                    }
                } else if (stdBmi.valid()) {
                    imports.emplace("std", stdBmi);
                    opts.modules.emplace();
                }
                for (const auto& [name, bmi] : imports) opts.modules->imports.emplace_back(name, b.artifactPath(bmi));
                if (opts.modules) opts.modules->mapFile = obj + ".map";
            }
            std::string sharedKey;
            if (sourceUses[src.members.empty() ? src.path : src.members.front()] > 1) {
                const std::string anyObj = "OBJ" + nm.objectSuffix;
                const std::string source = src.members.empty() ? src.path : "UNITY";
                for (const auto& x : tc.compile(opts, toolchain::CompileRequest{source, anyObj, anyObj + ".d"}).argv) sharedKey += x + "\n";
                for (const auto& m : src.members) sharedKey += m + "\n";
                for (const auto h : genHeaders) sharedKey += b.artifactPath(h) + "\n";
                if (const auto it = sharedObjects.find(sharedKey); it != sharedObjects.end()) {
                    objects.push_back(it->second);
                    objPaths.push_back(b.artifactPath(it->second));
                    continue;
                }
            }
            if (!src.members.empty()) b.addFile(src.path, src.content);
            if (opts.modules) addModuleMap(*opts.modules);
            toolchain::CompileRequest req{src.path, obj, obj + ".d"};
            auto inv = tc.compile(opts, req);
            Action a;
            a.kind = ActionKind::Compile;
            a.target = t.id.v;
            const char* lang = toolchain::label(src.language);
            if (src.members.empty())
                a.description = std::format("{} {}", lang, fp::relativeTo(src.path, meta.root, kCaseInsensitive));
            else
                a.description = std::format("{} {} (unity, {} files)", lang,
                                            fp::relativeTo(src.members.front(), meta.root, kCaseInsensitive), src.members.size());
            a.argv = std::move(inv.argv);
            a.depsStyle = inv.depsStyle;
            for (const auto& x : inv.implicitOutputs) a.implicitOutputs.push_back(b.artifact(x, ArtifactKind::Aux));
            a.hasDeps = true;
            a.unity = !src.members.empty();
            if (inv.depsStyle == toolchain::DepsStyle::GccDepfile) a.depfile = req.depfile;
            a.inputs.push_back(b.artifact(src.path, ArtifactKind::Source));
            for (const auto& m : src.members) a.implicitInputs.push_back(b.artifact(m, ArtifactKind::Source));
            if (pch) a.implicitInputs.push_back(pch->file);
            if (opts.pch && !opts.pch->defines.empty()) a.implicitInputs.push_back(b.artifact(opts.pch->defines, ArtifactKind::Source));
            a.projectPch = src.projectPch.has_value();
            // All of them: an indirect import's BMI can change while the one that imports it stays.
            for (const auto& [name, bmi] : imports) a.implicitInputs.push_back(bmi);
            a.orderOnly = genHeaders;
            const ArtifactId objId = b.artifact(obj, ArtifactKind::Object);
            a.outputs.push_back(objId);
            if (opts.modules && !opts.modules->bmi.empty()) a.outputs.push_back(b.artifact(opts.modules->bmi, ArtifactKind::Aux));
            // Early cutoff (Doc 18 L4): an unchanged object, or BMI, keeps its mtime.
            a.preserveIfEquivalent = a.outputs;
            a.restat = true;
            b.addAction(std::move(a));
            if (!sharedKey.empty()) sharedObjects.emplace(std::move(sharedKey), objId);
            objects.push_back(objId);
            objPaths.push_back(obj);
        }
        const auto addObject = [&](ArtifactId object) {
            if (std::ranges::contains(objects, object)) return;
            objects.push_back(object);
            objPaths.push_back(b.artifactPath(object));
        };
        if (t.kind != model::TargetKind::ObjectLibrary)
            for (const auto dep : t.directDeps)
                for (const auto object : libraryObjects[dep.v]) addObject(object);
        // Component builds on Windows (Doc 19 P8): the DLL exports every
        // function of its own objects (not the std module's or the PCH's).
        ArtifactId defFile;
        if (t.exportAll) {
            const std::string list = std::format("{}/obj/{}/exports.objects", bd, t.name);
            const std::string def = std::format("{}/obj/{}/exports.def", bd, t.name);
            std::string content;
            for (const auto& o : objPaths) content += fp::relativeTo(o, meta.root, kCaseInsensitive) + "\n";
            b.addFile(list, std::move(content));
            Action a;
            a.kind = ActionKind::Copy;
            a.target = t.id.v;
            a.description = std::format("EXPORTS {}", t.name);
            a.argv = {"__export-symbols", list, def};
            a.inputs = objects;
            a.implicitInputs.push_back(b.artifact(list, ArtifactKind::Source));
            a.restat = true;
            defFile = b.artifact(def, ArtifactKind::Aux);
            a.outputs.push_back(defFile);
            b.addAction(std::move(a));
        }
        // The std module's object holds its initializer, which importers call.
        if (stdObject.valid()) addObject(stdObject);
        // MSVC: the /Yc object carries the PCH's debug types; every user links it.
        for (const auto object : pchObjects) addObject(object);

        if (t.kind == model::TargetKind::ObjectLibrary) {
            info.outputs = objects;
            info.primaryOutput = objects.empty() ? b.artifact(std::format("{}/obj/{}", bd, t.name), ArtifactKind::Aux) : objects.front();
            libraryObjects[t.id.v] = std::move(objects);
            b.addTarget(std::move(info));
            continue;
        }

        if (t.kind == model::TargetKind::StaticLibrary) {
            const std::string out = std::format("{}/lib/{}{}{}", bd, nm.staticPrefix, t.outputName, nm.staticSuffix);
            // Root-relative members (Ninja runs in the root): thin archives then
            // store paths relative to themselves, the same in every checkout.
            std::vector<std::string> members;
            for (const auto& o : objPaths) members.push_back(fp::relativeTo(o, meta.root, kCaseInsensitive));
            if (members.empty()) {
                // Usage requirements only (e.g. shared warning flags): no archive, nothing
                // to link. MSVC's lib.exe writes no file for zero objects.
                info.primaryOutput = b.artifact(out, ArtifactKind::StaticLib);
                b.addTarget(std::move(info));
                continue;
            }
            toolchain::ArchiveRequest req{members, out, t.compile.deterministic, t.compile.lto};
            auto inv = tc.archive(req, "");  // rsp path filled below (depends on content)
            const std::string rsp = rspPathFor(inv.rspContent, out);
            inv = tc.archive(req, rsp);
            Action a;
            a.kind = ActionKind::Archive;
            a.target = t.id.v;
            a.description = std::format("LIB {}", fp::relativeTo(out, meta.root, kCaseInsensitive));
            a.argv = std::move(inv.argv);
            a.rspPath = rsp;
            a.rspContent = std::move(inv.rspContent);
            a.removeOutputFirst = inv.removeOutputFirst;
            a.inputs = objects;
            const ArtifactId outId = b.artifact(out, ArtifactKind::StaticLib);
            a.outputs.push_back(outId);
            b.addAction(std::move(a));
            linkArtifact[t.id.v] = outId;
            archiveMembers[t.id.v] = objects;
            primary[t.id.v] = outId;
            info.primaryOutput = outId;
            info.outputs.push_back(outId);
            b.addTarget(std::move(info));
            continue;
        }

        // ---- link (executable or shared library)
        const bool shared = t.kind == model::TargetKind::SharedLibrary;
        const std::string out = shared
            ? std::format("{}/bin/{}{}{}", bd, nm.sharedPrefix, t.outputName, nm.sharedSuffix)
            : std::format("{}/bin/{}{}", bd, t.outputName, nm.executableSuffix);
        toolchain::LinkRequest req;
        req.objects = objPaths;
        req.output = out;
        req.ltoCache = bd + "/lto-cache";
        if (shared && nm.hasImportLibs)
            req.importLib = std::format("{}/lib/{}{}{}", bd, nm.importPrefix, t.outputName, nm.importSuffix);
        if (defFile.valid()) req.defFile = b.artifactPath(defFile);
        if (shared && !nm.hasImportLibs) req.soname = std::format("{}{}{}", nm.sharedPrefix, t.outputName, nm.sharedSuffix);
        if ((tc.family() == toolchain::Family::Msvc || tc.family() == toolchain::Family::ClangCl) &&
            t.link.debugInfo != toolchain::DebugInfo::None)
            req.pdb = std::format("{}/bin/{}.pdb", bd, t.outputName);

        std::vector<ArtifactId> libInputs;
        for (auto dep : t.linkDeps)
            if (linkArtifact[dep.v].valid()) libInputs.push_back(linkArtifact[dep.v]);
        // Resolve library paths (artifacts were created by earlier targets, which
        // come first in the model's topological order).
        for (auto dep : t.linkDeps) {
            const auto& depT = pm.targets[dep.v];
            if (!linkArtifact[dep.v].valid()) continue;  // a static library without objects
            if (depT.kind == model::TargetKind::StaticLibrary)
                req.libraries.push_back(std::format("{}/lib/{}{}{}", bd, nm.staticPrefix, depT.outputName, nm.staticSuffix));
            else if (nm.hasImportLibs)
                req.libraries.push_back(std::format("{}/lib/{}{}{}", bd, nm.importPrefix, depT.outputName, nm.importSuffix));
            else
                req.libraries.push_back(std::format("{}/bin/{}{}{}", bd, nm.sharedPrefix, depT.outputName, nm.sharedSuffix));
        }
        req.libraries.insert(req.libraries.end(), t.linkLibraries.begin(), t.linkLibraries.end());

        req.oneOfMany = manyPrograms && !shared && (t.test || pm.config.component);
        auto inv = tc.link(t.link, req, "");
        const bool incremental = std::ranges::any_of(inv.implicitOutputs, [](const std::string& x) { return x.ends_with(".ilk"); });
        if (incremental) {
            if (!lastFunction.valid()) {
                lastFunction = b.artifact(bd + "/last_function.obj", ArtifactKind::Source);
                b.addFile(b.artifactPath(lastFunction), toolchain::msvcLastFunctionObject());
            }
            req.objects.push_back(b.artifactPath(lastFunction));
            inv = tc.link(t.link, req, "");
        }
        const std::string rsp = rspPathFor(inv.rspContent, out);
        inv = tc.link(t.link, req, rsp);
        Action a;
        a.kind = ActionKind::Link;
        a.target = t.id.v;
        a.description = std::format("LINK {}", fp::relativeTo(out, meta.root, kCaseInsensitive));
        a.argv = std::move(inv.argv);
        a.rspPath = rsp;
        a.rspContent = std::move(inv.rspContent);
        a.removeOutputFirst = inv.removeOutputFirst;
        a.pool = "link";
        a.inputs = objects;
        a.inputs.insert(a.inputs.end(), libInputs.begin(), libInputs.end());
        if (incremental) a.inputs.push_back(lastFunction);
        if (defFile.valid()) a.implicitInputs.push_back(defFile);
        for (auto dep : t.linkDeps)
            a.implicitInputs.insert(a.implicitInputs.end(), archiveMembers[dep.v].begin(), archiveMembers[dep.v].end());
        // Prebuilt libraries named by absolute path (package link items, Doc 9
        // §9.6) are inputs too: a rebuilt dependency relinks.
        for (const auto& lib : t.linkLibraries)
            if (!lib.starts_with('-') && fp::isAbsolutePath(lib) && isRegularFile(lib))
                a.inputs.push_back(b.artifact(lib, ArtifactKind::Source));
        const ArtifactId outId = b.artifact(out, shared ? ArtifactKind::SharedLib : ArtifactKind::Executable);
        a.outputs.push_back(outId);
        info.primaryOutput = outId;
        info.outputs.push_back(outId);
        ArtifactId linkAgainst = outId;
        if (!req.importLib.empty()) {
            const ArtifactId imp = b.artifact(req.importLib, ArtifactKind::ImportLib);
            a.implicitOutputs.push_back(imp);
            a.preserveIfEquivalent.push_back(imp);
            a.restat = true;  // early cutoff: consumers relink only if the import lib changed
            linkAgainst = imp;
            info.outputs.push_back(imp);
        }
        for (const auto& extra : inv.implicitOutputs) {
            const auto kind = extra.ends_with(".pdb") ? ArtifactKind::Pdb : ArtifactKind::Aux;
            a.implicitOutputs.push_back(b.artifact(extra, kind));
        }
        // Component builds (Doc 19 P8): consumers depend on the library's
        // exported symbols, written only when they change, so an edit inside
        // a library relinks that library alone.
        std::optional<Action> iface;
        if (shared && !nm.hasImportLibs && pm.config.component) {
            const std::string ifs = std::format("{}/lib/{}.interface", bd, t.outputName);
            iface.emplace();
            iface->kind = ActionKind::Copy;
            iface->target = t.id.v;
            iface->description = std::format("IFACE {}", fp::relativeTo(out, meta.root, kCaseInsensitive));
            iface->argv = {"__elf-interface", out, ifs};
            iface->inputs.push_back(outId);
            iface->restat = true;
            linkAgainst = b.artifact(ifs, ArtifactKind::Aux);
            iface->outputs.push_back(linkAgainst);
        }
        // Executables need the shared libraries they load to exist at run time;
        // they all live in bin/, so an order-only edge is enough.
        for (auto dep : t.linkDeps) {
            if (pm.targets[dep.v].kind == model::TargetKind::SharedLibrary && nm.hasImportLibs)
                a.orderOnly.push_back(primary[dep.v]);
        }
        b.addAction(std::move(a));
        if (iface) b.addAction(std::move(*iface));
        // Copy the package DLLs the image imports next to it (Doc 9 §9.6.1).
        if (!t.runtimeSearchDirs.empty()) {
            Action d;
            d.kind = ActionKind::Deploy;
            d.target = t.id.v;
            d.description = std::format("DLLS {}", fp::relativeTo(out, meta.root, kCaseInsensitive));
            d.argv = t.runtimeSearchDirs;
            d.inputs.push_back(outId);
            const std::string stamp = std::format("{}/obj/{}/deploy.stamp", bd, t.name);
            const ArtifactId stampId = b.artifact(stamp, ArtifactKind::Stamp);
            d.outputs.push_back(stampId);
            d.depfile = stamp + ".d";
            d.hasDeps = true;
            d.restat = true;
            info.outputs.push_back(stampId);
            b.addAction(std::move(d));
        }
        linkArtifact[t.id.v] = linkAgainst;
        primary[t.id.v] = outId;
        b.addTarget(std::move(info));
    }

    b.shareFunctions(pm.sharedFunctions);
    return std::move(b).freeze();
}

}  // namespace windhover::graph
