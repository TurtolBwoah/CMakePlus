// Visual Studio "Open Folder" files (Doc 4 §4.C.6, Doc 17 Q6, spike S10):
// .vs/tasks.vs.json builds through cmakeplus, .vs/launch.vs.json lists every
// program and test for F5, CppProperties.json feeds IntelliSense.
#include <cmakeplus/export/export.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <format>
#include <set>

namespace cmakeplus::exporter {

namespace {

std::string windowsPath(std::string p) {
    for (auto& c : p)
        if (c == '/') c = '\\';
    return p;
}

std::string quotedList(const std::vector<std::string>& v, std::string_view indent) {
    std::string o = "[";
    for (std::size_t i = 0; i < v.size(); ++i) {
        o += i ? ",\n" : "\n";
        o += std::format("{}\"{}\"", indent, jsonEscape(v[i]));
    }
    o += v.empty() ? "]" : std::format("\n{}]", indent.substr(0, indent.size() >= 2 ? indent.size() - 2 : 0));
    return o;
}

// Include folders and defines used by the configuration's compiles (the union:
// CppProperties.json has one set per configuration, not per file).
void collectIntelliSense(const graph::Graph& g, std::vector<std::string>& includes, std::vector<std::string>& defines) {
    std::set<std::string> seenInc, seenDef;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Compile) continue;
        for (std::size_t i = 1; i < a.argv.size(); ++i) {
            std::string_view x = a.argv[i];
            std::string inc, def;
            for (std::string_view p : {"/external:I", "/I", "-isystem", "-I"})
                if (x.starts_with(p) && x.size() > p.size()) {
                    inc = std::string(x.substr(p.size()));
                    break;
                }
            if ((x == "-I" || x == "/I" || x == "-isystem") && i + 1 < a.argv.size()) inc = a.argv[++i];
            if ((x.starts_with("/D") || x.starts_with("-D")) && x.size() > 2) def = std::string(x.substr(2));
            if (!inc.empty()) {
                if (!fp::isAbsolutePath(inc)) inc = g.meta().root + "/" + inc;
                inc = windowsPath(inc);
                if (seenInc.insert(inc).second) includes.push_back(inc);
            }
            if (!def.empty() && seenDef.insert(def).second) defines.push_back(def);
        }
    }
}

}  // namespace

VisualStudioFiles visualStudioFiles(const std::vector<const graph::Graph*>& configs, std::string_view cmakeplusExe) {
    VisualStudioFiles f;
    const std::string exe = windowsPath(std::string(cmakeplusExe));

    // tasks.vs.json: Build / Rebuild / Clean on the folder run cmakeplus, one
    // set per configuration (the first is the default).
    std::string tasks = "{\n  \"version\": \"0.2.1\",\n  \"tasks\": [";
    bool first = true;
    auto task = [&](const std::string& label, const std::vector<std::string>& args, std::string_view context) {
        tasks += first ? "\n" : ",\n";
        first = false;
        tasks += "    {\n";
        tasks += std::format("      \"taskLabel\": \"{}\",\n", jsonEscape(label));
        tasks += "      \"appliesTo\": \"/\",\n      \"type\": \"launch\",\n";
        tasks += std::format("      \"command\": \"{}\",\n", jsonEscape(exe));
        tasks += std::format("      \"args\": {},\n", quotedList(args, "        "));
        tasks += "      \"workingDirectory\": \"${workspaceRoot}\"";
        if (!context.empty()) tasks += std::format(",\n      \"contextType\": \"{}\"", context);
        tasks += "\n    }";
    };
    for (std::size_t i = 0; i < configs.size(); ++i) {
        const auto& cfg = configs[i]->meta().config;
        const bool def = i == 0;  // Build/Rebuild/Clean bind to the default configuration
        task(std::format("cmakeplus build ({})", cfg), {"build", "-c", cfg}, def ? "build" : "");
        task(std::format("cmakeplus clean ({})", cfg), {"clean", "-c", cfg}, def ? "clean" : "");
        task(std::format("cmakeplus test ({})", cfg), {"test", "-c", cfg}, "");
    }
    tasks += "\n  ]\n}\n";
    f.tasks = std::move(tasks);

    // launch.vs.json: one debug target per program and test, per configuration.
    std::string launch = "{\n  \"version\": \"0.2.1\",\n  \"defaults\": {},\n  \"configurations\": [";
    first = true;
    for (const auto* g : configs) {
        for (const auto& t : g->targets()) {
            if (t.kind != model::TargetKind::Executable) continue;  // programs and tests
            if (!t.primaryOutput.valid()) continue;
            const std::string program = fp::relativeTo(g->artifact(t.primaryOutput).path, g->meta().root, true);
            launch += first ? "\n" : ",\n";
            first = false;
            launch += "    {\n      \"type\": \"default\",\n";
            launch += std::format("      \"project\": \"{}\",\n", jsonEscape(windowsPath(program)));
            launch += std::format("      \"name\": \"{} ({})\",\n", jsonEscape(t.name), jsonEscape(g->meta().config));
            launch += "      \"currentDir\": \"${workspaceRoot}\"\n    }";
        }
    }
    launch += first ? "]\n}\n" : "\n  ]\n}\n";
    f.launch = std::move(launch);

    // CppProperties.json: IntelliSense per configuration.
    std::string props = "{\n  \"configurations\": [";
    first = true;
    for (const auto* g : configs) {
        std::vector<std::string> includes, defines;
        collectIntelliSense(*g, includes, defines);
        const bool msvc = g->meta().family == toolchain::Family::Msvc || g->meta().family == toolchain::Family::ClangCl;
        props += first ? "\n" : ",\n";
        first = false;
        props += "    {\n";
        props += std::format("      \"name\": \"{}\",\n", jsonEscape(g->meta().config));
        props += std::format("      \"intelliSenseMode\": \"{}\",\n",
                             g->meta().family == toolchain::Family::ClangCl ? "windows-clang-x64"
                             : msvc                                         ? "windows-msvc-x64"
                                                                            : "linux-gcc-x64");
        props += std::format("      \"includePath\": {},\n", quotedList(includes, "        "));
        props += std::format("      \"defines\": {}\n    }}", quotedList(defines, "        "));
    }
    props += first ? "]\n}\n" : "\n  ]\n}\n";
    f.cppProperties = std::move(props);
    return f;
}

}  // namespace cmakeplus::exporter
