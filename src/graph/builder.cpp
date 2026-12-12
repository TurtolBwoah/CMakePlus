// Plans the action graph for a project model (Doc 16 §16.7).
#include <cmakeplus/graph/graph.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <format>

namespace cmakeplus::graph {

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

    const std::string bd = meta.buildDir;
    const auto& nm = tc.naming();
    GraphBuilder b(meta, kCaseInsensitive);

    // Per target: the artifact other targets link against.
    std::vector<ArtifactId> linkArtifact(pm.targets.size());
    std::vector<ArtifactId> primary(pm.targets.size());

    auto rspPathFor = [&](std::string_view content, std::string_view salt) {
        fp::Hasher h;
        h.field("rsp", content);
        h.field("salt", salt);
        return std::format("{}/rsp/{}.rsp", bd, h.finish().hexPrefix(16));
    };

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
            } else {
                a.argv.push_back(ga.tool);
                a.implicitInputs.push_back(b.artifact(ga.tool, ArtifactKind::Source));
            }
            a.argv.insert(a.argv.end(), ga.args.begin(), ga.args.end());
            for (const auto& in : ga.inputs) a.inputs.push_back(b.artifact(in, ArtifactKind::Source));
            for (const auto& out : ga.outputs) {
                a.outputs.push_back(b.artifact(out, ArtifactKind::Generated));
                const std::string rel = fp::relativeTo(out, t.genDir, kCaseInsensitive);
                a.stagedOutputs.push_back(fp::joinPath(t.genDir + "/.new", rel));
            }
            a.restat = ga.restat;
            b.addAction(std::move(a));
        }
        std::vector<ArtifactId> genHeaders;
        for (const auto& h : t.genHeaderDeps) genHeaders.push_back(b.artifact(h, ArtifactKind::Generated));

        // ---- compile
        std::vector<ArtifactId> objects;
        std::vector<std::string> objPaths;
        for (const auto& src : t.sources) {
            const std::string rel = src.relPath;
            const std::string obj = std::format("{}/obj/{}/{}_{}{}", bd, t.name,
                                                fp::hashBytes(rel).hexPrefix(8), stemOf(rel), nm.objectSuffix);
            toolchain::CompileOptions opts = t.compile;
            opts.language = src.language;
            toolchain::CompileRequest req{src.path, obj, obj + ".d"};
            auto inv = tc.compile(opts, req);
            Action a;
            a.kind = ActionKind::Compile;
            a.target = t.id.v;
            a.description = std::format("{} {}", src.language == toolchain::Language::C ? "CC" : "CXX",
                                        fp::relativeTo(src.path, meta.root, kCaseInsensitive));
            a.argv = std::move(inv.argv);
            a.depsStyle = inv.depsStyle;
            a.hasDeps = true;
            if (inv.depsStyle == toolchain::DepsStyle::GccDepfile) a.depfile = req.depfile;
            a.inputs.push_back(b.artifact(src.path, ArtifactKind::Source));
            a.orderOnly = genHeaders;
            const ArtifactId objId = b.artifact(obj, ArtifactKind::Object);
            a.outputs.push_back(objId);
            b.addAction(std::move(a));
            objects.push_back(objId);
            objPaths.push_back(obj);
        }

        if (t.kind == model::TargetKind::StaticLibrary) {
            const std::string out = std::format("{}/lib/{}{}{}", bd, nm.staticPrefix, t.outputName, nm.staticSuffix);
            toolchain::ArchiveRequest req{objPaths, out};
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
        if (shared && nm.hasImportLibs)
            req.importLib = std::format("{}/lib/{}{}", bd, t.outputName, nm.importSuffix);
        if (shared && !nm.hasImportLibs) req.soname = std::format("{}{}{}", nm.sharedPrefix, t.outputName, nm.sharedSuffix);
        if (tc.family() == toolchain::Family::Msvc && t.link.debugInfo == toolchain::DebugInfo::Embedded)
            req.pdb = std::format("{}/bin/{}.pdb", bd, t.outputName);

        std::vector<ArtifactId> libInputs;
        for (auto dep : t.linkDeps) libInputs.push_back(linkArtifact[dep.v]);
        // Resolve library paths (artifacts were created by earlier targets, which
        // come first in the model's topological order).
        for (auto dep : t.linkDeps) {
            const auto& depT = pm.targets[dep.v];
            if (depT.kind == model::TargetKind::StaticLibrary)
                req.libraries.push_back(std::format("{}/lib/{}{}{}", bd, nm.staticPrefix, depT.outputName, nm.staticSuffix));
            else if (nm.hasImportLibs)
                req.libraries.push_back(std::format("{}/lib/{}{}", bd, depT.outputName, nm.importSuffix));
            else
                req.libraries.push_back(std::format("{}/bin/{}{}{}", bd, nm.sharedPrefix, depT.outputName, nm.sharedSuffix));
        }
        req.libraries.insert(req.libraries.end(), t.linkLibraries.begin(), t.linkLibraries.end());

        auto inv = tc.link(t.link, req, "");
        const std::string rsp = rspPathFor(inv.rspContent, out);
        inv = tc.link(t.link, req, rsp);
        Action a;
        a.kind = ActionKind::Link;
        a.target = t.id.v;
        a.description = std::format("LINK {}", fp::relativeTo(out, meta.root, kCaseInsensitive));
        a.argv = std::move(inv.argv);
        a.rspPath = rsp;
        a.rspContent = std::move(inv.rspContent);
        a.pool = "link";
        a.inputs = objects;
        a.inputs.insert(a.inputs.end(), libInputs.begin(), libInputs.end());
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
        // Executables need the shared libraries they load to exist at run time;
        // they all live in bin/, so an order-only edge is enough.
        for (auto dep : t.linkDeps) {
            if (pm.targets[dep.v].kind == model::TargetKind::SharedLibrary && nm.hasImportLibs)
                a.orderOnly.push_back(primary[dep.v]);
        }
        b.addAction(std::move(a));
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

    return std::move(b).freeze();
}

}  // namespace cmakeplus::graph
