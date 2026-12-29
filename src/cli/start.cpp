// `wind new` and `wind run`: from nothing to a running program.
#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/model/model.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace windhover::cli {

namespace fs = std::filesystem;

namespace {

// Patterns for the sources that are there: "src/**/*.cpp", or "*.cpp" next to the manifest.
std::vector<std::string> existingSources(const fs::path& dir) {
    static const std::set<std::string> kExtensions{".c", ".cc", ".cpp", ".cxx"};
    std::set<std::string> found;
    std::error_code ec;
    const auto look = [&](const fs::path& file, std::string_view prefix) {
        if (const std::string ext = platform::toUtf8(file.extension()); kExtensions.contains(ext)) found.insert(std::format("{}*{}", prefix, ext));
    };
    for (fs::recursive_directory_iterator i(dir / "src", fs::directory_options::skip_permission_denied, ec), end; !ec && i != end; i.increment(ec))
        look(i->path(), "src/**/");
    if (found.empty())
        for (fs::directory_iterator i(dir, ec), end; !ec && i != end; i.increment(ec)) look(i->path(), "");
    return {found.begin(), found.end()};
}

}  // namespace

int cmdNew(Session& s, const std::vector<std::string>& args) {
    const fs::path base = s.global.directory.empty() ? fs::path(".") : s.global.directory;
    const fs::path dir = args.empty() ? base : base / platform::fromUtf8(args.front());
    const auto refuse = [&](std::string message, std::string help) {
        diag::Error e = diag::makeError("", std::move(message));
        e.help.push_back(std::move(help));
        s.report(e);
        return kUsage;
    };
    const std::string cd = args.empty() ? "" : std::format("cd {}\n  ", args.front().find(' ') == std::string::npos ? args.front() : '"' + args.front() + '"');
    if (manifest::hasManifest(dir)) return refuse("there is already a Windhover project here", "`wind run` builds and starts it");
    if (platform::statFile(dir / "CMakeLists.txt").exists) return refuse("this is a CMake project", "`wind import` writes a windhover.toml for it");

    const std::string name = manifest::nameOfFolder(dir);
    auto sources = existingSources(dir);
    std::vector<std::pair<std::string, std::string>> files;
    if (sources.empty()) {
        sources.push_back("src/**/*.cpp");
        files.emplace_back("src/main.cpp", std::format("#include <iostream>\n\nint main() {{\n    std::cout << \"Hello from {}!\\n\";\n}}\n", name));
    }
    std::string list;
    for (const auto& p : sources) list += std::format("{}\"{}\"", list.empty() ? "" : ", ", p);
    files.emplace_back(manifest::kManifestName, std::format("format = 1\n\n[project]\nname = \"{0}\"\ncxx_std = \"c++20\"\n\n"
                                                            "[target.{0}]\ntype = \"executable\"\nsources = [{1}]\n", name, list));
    if (!platform::statFile(dir / ".gitignore").exists) files.emplace_back(".gitignore", "/out/\n/.windhover/\n/compile_commands.json\n");
    std::string made;
    for (const auto& [file, text] : files) {
        if (auto w = platform::atomicWrite(dir / platform::fromUtf8(file), text); !w) {
            s.report(w.error());
            return kInternal;
        }
        made += "  " + file + "\n";
    }
    diag::write(diag::Stream::Out, std::format("created the project '{}':\n{}\nbuild and start it:\n  {}wind run\n", name, made, cd));
    return kOk;
}

int cmdRun(Session& s, BuildOptions o, const std::vector<std::string>& args) {
    using manifest::TargetType;
    const auto runs = [](const manifest::Target& t) { return t.type.value == TargetType::Executable || t.type.value == TargetType::Test; };
    const auto& targets = s.manifest->targets;
    if (o.targets.empty()) {
        // The only program there is: of the workspace member we are in, else of the project.
        const auto scope = defaultTargets(s);
        std::string all;
        for (const auto& t : targets) {
            if (t.type.value != TargetType::Executable || (t.hostTool && t.hostTool->value)) continue;
            if (!scope.empty() && std::ranges::find(scope, t.name.value) == scope.end()) continue;
            o.targets.push_back(t.name.value);
            all += (all.empty() ? "" : ", ") + t.name.value;
        }
        if (o.targets.size() != 1) {
            diag::Error e = diag::makeError("", o.targets.empty() ? "there is no program to run" : "there are several programs to run");
            e.help.push_back(o.targets.empty() ? "add a target with type = \"executable\"; `wind test` runs the tests"
                                               : std::format("name one, as in `wind run {}`: {}", o.targets.front(), all));
            s.report(e);
            return kUsage;
        }
    }
    const std::string name = o.targets.front();
    if (const auto t = std::ranges::find_if(targets, [&](const manifest::Target& x) { return x.name.value == name; }); t != targets.end() && !runs(*t)) {
        s.report(diag::makeError("", std::format("'{}' is a library, not a program", name)));
        return kUsage;
    }
    if (const int rc = cmdBuild(s, o); rc != kOk) return rc;  // reports an unknown target
    const auto p = prepare(s, o.config.value_or(model::configNames(*s.manifest).front()));
    if (!p) return kUsage;
    const auto runner = programRunner(s, p->toolchain->platform());
    if (!runner) return kUsage;
    const auto built = p->graph->targets();
    const auto target = std::ranges::find_if(built, [&](const graph::TargetInfo& t) { return t.name == name; });
    std::vector<std::string> command = *runner;
    command.push_back(p->graph->artifact(target->primaryOutput).path);
    command.insert(command.end(), args.begin(), args.end());
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(command.front());
    spec.args.assign(command.begin() + 1, command.end());
    spec.cwd = s.global.directory;
    const auto r = platform::runInteractive(spec);
    if (!r) s.report(r.error());
    return r ? *r : kInternal;
}

}  // namespace windhover::cli
